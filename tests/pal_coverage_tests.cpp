#include <SDL2/SDL.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include "audio.h"
#include "cheats.h"
#include "dos/dos_kernel.h"
#include "dos/embedded_vfs.h"
#include "dos/ems.h"
#include "dos/keyboard.h"
#include "dos/mouse.h"
#include "dos/vfs.h"
#include "dos/xms.h"
#include "emu_session.h"
#include "endings.h"
#include "fast_travel.h"
#include "fast_travel_overlay.h"
#include "frame_mailbox.h"
#include "frame_profiler.h"
#include "game_manifest.h"
#include "glyph_layer.h"
#include "gpu/gl_loader.h"
#include "gpu/gl_renderer.h"
#include "gpu/gl_shaders.h"
#include "gpu/gpu_frame_mailbox.h"
#include "host_channel.h"
#include "machine.h"
#include "midi_synth.h"
#include "mpu401.h"
#include "palette_smoother.h"
#include "present_tracker.h"
#include "render_policy.h"
#include "runtime_cli.h"
#include "sdl_host.h"
#include "upscaler.h"
#include "util/byte_util.h"
#include "util/png_io.h"
#include "util/string_util.h"
#include "util/thread_pool.h"
#include "util/win32_platform.h"
#include "video.h"

namespace {

int* g_ext_passed = nullptr;
int* g_ext_failures = nullptr;

#define EXT_TRUE(cond)                                                        \
  do {                                                                        \
    if (!(cond)) {                                                            \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXT_TRUE("   \
                << #cond << ")\n";                                            \
      ++(*g_ext_failures);                                                    \
    } else {                                                                  \
      ++(*g_ext_passed);                                                      \
    }                                                                         \
  } while (0)

template <typename T>
void ext_print_val(std::ostream& os, const T& v) {
  if constexpr (std::is_enum_v<T>) {
    os << static_cast<std::underlying_type_t<T>>(v);
  } else {
    os << v;
  }
}

#define EXT_EQ(a, b)                                                          \
  do {                                                                        \
    const auto _va = (a);                                                     \
    const auto _vb = (b);                                                     \
    if (!(_va == _vb)) {                                                      \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXT_EQ("     \
                << #a << ", " << #b << ") got ";                              \
      ext_print_val(std::cerr, _va);                                          \
      std::cerr << " vs ";                                                    \
      ext_print_val(std::cerr, _vb);                                          \
      std::cerr << "\n";                                                      \
      ++(*g_ext_failures);                                                    \
    } else {                                                                  \
      ++(*g_ext_passed);                                                      \
    }                                                                         \
  } while (0)

unsigned long ext_current_pid() noexcept {
#ifdef _WIN32
  return static_cast<unsigned long>(_getpid());
#else
  return static_cast<unsigned long>(getpid());
#endif
}

struct ExtTempDir {
  std::filesystem::path path;
  explicit ExtTempDir(const char* prefix) {
    static std::atomic<int> counter{0};
    const auto tmp_root = std::filesystem::temp_directory_path();
    const unsigned long pid = ext_current_pid();
    for (int attempt = 0; attempt < 64; ++attempt) {
      const auto tick = static_cast<unsigned long long>(
          std::chrono::steady_clock::now().time_since_epoch().count());
      auto cand = tmp_root / (std::string(prefix) + "_" + std::to_string(pid) +
                              "_" + std::to_string(tick) + "_" +
                              std::to_string(counter.fetch_add(1)));
      std::error_code ec;
      if (std::filesystem::create_directory(cand, ec) && !ec) {
        path = std::move(cand);
        return;
      }
    }
    throw std::runtime_error("Failed to create unique ExtTempDir");
  }
  ~ExtTempDir() {
    if (!path.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
  }
};

void ext_write_bytes(const std::filesystem::path& p,
                     const std::vector<std::uint8_t>& data) {
  std::filesystem::create_directories(p.parent_path());
  std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
  if (!data.empty()) {
    ofs.write(reinterpret_cast<const char*>(data.data()),
              static_cast<std::streamsize>(data.size()));
  }
  ofs.flush();
  EXT_TRUE(ofs.good());
}

void ext_write_le16(std::uint8_t* p, std::uint16_t v) {
  p[0] = static_cast<std::uint8_t>(v & 0xFFu);
  p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
}

std::uint16_t ext_read_le16(const std::uint8_t* p) {
  return static_cast<std::uint16_t>(p[0]) |
         (static_cast<std::uint16_t>(p[1]) << 8);
}

void ext_write_le32(std::uint8_t* p, std::uint32_t v) {
  ext_write_le16(p, static_cast<std::uint16_t>(v & 0xFFFFu));
  ext_write_le16(p + 2, static_cast<std::uint16_t>((v >> 16) & 0xFFFFu));
}

std::uint32_t ext_read_le32(const std::uint8_t* p) {
  return static_cast<std::uint32_t>(ext_read_le16(p)) |
         (static_cast<std::uint32_t>(ext_read_le16(p + 2)) << 16);
}

void write_guest_str(std::uint8_t* ram, std::uint16_t seg, std::uint16_t off,
                     std::string_view s) {
  const std::uint32_t lin = (static_cast<std::uint32_t>(seg) << 4) + off;
  std::memcpy(ram + lin, s.data(), s.size());
  ram[lin + s.size()] = 0u;
}

// Builds a minimal valid DOS MZ executable with optional relocation entry.
std::vector<std::uint8_t> build_synthetic_mz_exe(
    const std::vector<std::uint8_t>& code, bool with_reloc,
    std::uint16_t reloc_off = 0u, bool corrupt_reloc = false) {
  std::vector<std::uint8_t> exe(0x200u + code.size(), 0u);
  exe[0] = 'M';
  exe[1] = 'Z';
  const std::size_t total = exe.size();
  const auto pages = static_cast<std::uint16_t>((total + 511u) / 512u);
  const auto rem = static_cast<std::uint16_t>(total % 512u);
  ext_write_le16(exe.data() + 0x02u, rem);
  ext_write_le16(exe.data() + 0x04u, pages);
  ext_write_le16(exe.data() + 0x06u, with_reloc ? 1u : 0u);  // e_crlc
  ext_write_le16(exe.data() + 0x08u, 0x0020u);               // e_cparhdr = 512B
  ext_write_le16(exe.data() + 0x0Au, 0x0040u);               // e_minalloc
  ext_write_le16(exe.data() + 0x0Cu, 0x0100u);               // e_maxalloc
  ext_write_le16(exe.data() + 0x0Eu, 0x0020u);               // e_ss
  ext_write_le16(exe.data() + 0x10u, 0x0200u);               // e_sp
  ext_write_le16(exe.data() + 0x14u, 0x0000u);               // e_ip
  ext_write_le16(exe.data() + 0x16u, 0x0000u);               // e_cs
  ext_write_le16(exe.data() + 0x18u, 0x0040u);               // e_lfarlc
  if (with_reloc) {
    ext_write_le16(exe.data() + 0x40u, reloc_off);
    ext_write_le16(exe.data() + 0x42u, corrupt_reloc ? 0x9000u : 0x0000u);
  }
  std::memcpy(exe.data() + 0x200u, code.data(), code.size());
  return exe;
}

// ============================================================================
// 1. Exhaustive DosKernel INT 21h / INT 20h / INT 16h / MCB / MZ EXEC tests
// ============================================================================
void test_dos_kernel_comprehensive() {
  using namespace pal;

  ExtTempDir td("pal_dos_cov");
  const auto gdir = td.path / "game";
  const auto sdir = td.path / "save";
  std::filesystem::create_directories(gdir);
  std::filesystem::create_directories(sdir);
  ext_write_bytes(gdir / "ALPHA.DAT", {'A', 'L', 'P', 'H', 'A', '1', '2', '3'});
  ext_write_bytes(gdir / "BETA.DAT", {'B', 'E', 'T', 'A'});

  // Build an embedded VFS with two files (one regular, one .RPG)
  std::vector<EmbeddedRawFile> emb_files = {
      {"EMB.DAT", {'E', 'M', 'B', 'E', 'D'}},
      {"9.RPG", {'S', 'A', 'V', 'E'}},
  };
  std::string err;
  auto evfs = EmbeddedGameVfs::from_raw_files(emb_files, &err);
  EXT_TRUE(evfs != nullptr);

  // Child COM (returns via INT 20h), Child TSR (returns via AH=31h), Child MZ
  // EXE (with relocation and returns via AH=4Ch with code 0x37).
  const std::vector<std::uint8_t> child_com = {0xCDu, 0x20u};
  ext_write_bytes(gdir / "CHILD.COM", child_com);

  const std::vector<std::uint8_t> tsr_com = {
      0xBAu, 0x20u, 0x00u,  // mov dx, 0x20 paras
      0xB8u, 0x05u, 0x31u,  // mov ax, 3105h (TSR)
      0xCDu, 0x21u,
  };
  ext_write_bytes(gdir / "TSR.COM", tsr_com);

  // Verify MZ relocation fixup actually patched word at +1 to match CS (load_seg):
  // returns exit code 0x37 on match, 0x99 on mismatch!
  const std::vector<std::uint8_t> mz_code = {
      0xB8u, 0x00u, 0x00u,  // mov ax, <relocated seg> (reloc at +1 -> load_seg)
      0x8Cu, 0xCBu,         // mov bx, cs
      0x39u, 0xD8u,         // cmp ax, bx
      0x75u, 0x05u,         // jne fail (+5)
      0xB8u, 0x37u, 0x4Cu,  // mov ax, 4C37h
      0xCDu, 0x21u,         // int 21h
      0xB8u, 0x99u, 0x4Cu,  // fail: mov ax, 4C99h
      0xCDu, 0x21u,         // int 21h
  };
  ext_write_bytes(gdir / "CHILD.EXE",
                  build_synthetic_mz_exe(mz_code, true, 1u, false));
  ext_write_bytes(gdir / "BADREL.EXE",
                  build_synthetic_mz_exe(mz_code, true, 1u, true));
  ext_write_bytes(gdir / "SHORT.EXE", {'M', 'Z', 1, 2});
  ext_write_bytes(gdir / "EMPTY.EXE", {});
  {
    // Malformed MZ variants: e_cp == 0, hdr_bytes >= size, huge COM > 0xFE00
    std::vector<std::uint8_t> zcp(64, 0);
    zcp[0] = 'M'; zcp[1] = 'Z';
    ext_write_le16(zcp.data() + 4, 0u);  // e_cp == 0
    ext_write_bytes(gdir / "ZCP.EXE", zcp);
    std::vector<std::uint8_t> bighdr(64, 0);
    bighdr[0] = 'Z'; bighdr[1] = 'M';    // ZM magic
    ext_write_le16(bighdr.data() + 4, 1u);
    ext_write_le16(bighdr.data() + 8, 100u);  // hdr_bytes = 1600 >= 64
    ext_write_bytes(gdir / "BIGHDR.EXE", bighdr);
    std::vector<std::uint8_t> bigcom(0xFE10u, 0x90u);
    ext_write_bytes(gdir / "BIG.COM", bigcom);
  }

  // Root COM program that stays alive while we call INT 21h / INT 16h directly
  const std::vector<std::uint8_t> root_com = {0x90u, 0xEBu, 0xFEu};
  ext_write_bytes(gdir / "ROOT.COM", root_com);

  MachineConfig cfg;
  cfg.game_dir = gdir;
  cfg.save_dir = sdir;
  cfg.embedded_vfs = evfs;
  cfg.deterministic = true;
  X86Machine m(cfg);
  EXT_TRUE(m.boot("ROOT.COM", "arg1"));
  auto* e = m.emu();
  auto* ram = m.guest_ram();
  auto& dos = m.dos();
  EXT_TRUE(dos.root_psp() != 0u);
  EXT_EQ(dos.root_exe_upper(), "ROOT.COM");

  // Shrink root PSP via INT 21h AH=4Ah so plenty of free MCB space exists
  x86emu_set_seg_register(e, e->x86.R_ES_SEL, dos.current_psp());
  e->x86.R_AX = 0x4A00u;
  e->x86.R_BX = 0x0400u;
  dos.handle_int21(e);
  EXT_EQ(e->x86.R_EFLG & FB_CF, 0u);

  // Allocation strategies: FirstFit (0), BestFit (1), LastFit (2) + UMB link
  e->x86.R_AX = 0x5801u;
  e->x86.R_BX = 0x0002u;  // LastFit
  dos.handle_int21(e);
  EXT_EQ(dos.allocation_strategy(), 2u);
  e->x86.R_AX = 0x5800u;
  dos.handle_int21(e);
  EXT_EQ(e->x86.R_AX, 2u);
  e->x86.R_AX = 0x5803u;
  e->x86.R_BX = 1u;
  dos.handle_int21(e);
  e->x86.R_AX = 0x5802u;
  dos.handle_int21(e);
  EXT_EQ(e->x86.R_AL, 1u);
  e->x86.R_AX = 0x5899u;  // Invalid subfunction
  dos.handle_int21(e);
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);

  // Allocate with LastFit, then BestFit with holes, then OOM & invalid free/resize
  e->x86.R_AH = 0x48u;
  e->x86.R_BX = 0x0040u;
  dos.handle_int21(e);
  EXT_EQ(e->x86.R_EFLG & FB_CF, 0u);
  const std::uint16_t last_seg = e->x86.R_AX;

  e->x86.R_AX = 0x5801u;
  e->x86.R_BX = 0x0000u;  // FirstFit
  dos.handle_int21(e);
  auto s1 = dos.mcb_alloc(0x0080u, dos.current_psp());
  auto s2 = dos.mcb_alloc(0x0020u, dos.current_psp());
  auto s3 = dos.mcb_alloc(0x0030u, dos.current_psp());
  auto s4 = dos.mcb_alloc(0x0020u, dos.current_psp());
  EXT_TRUE(s1 && s2 && s3 && s4);
  EXT_TRUE(dos.mcb_free(*s1));
  EXT_TRUE(dos.mcb_free(*s3));  // Smaller hole (0x30) vs larger hole (0x80)
  e->x86.R_AX = 0x5801u;
  e->x86.R_BX = 0x0001u;  // BestFit should pick 0x30 hole!
  dos.handle_int21(e);
  auto s_best = dos.mcb_alloc(0x0028u, dos.current_psp());
  EXT_TRUE(s_best.has_value());
  EXT_EQ(*s_best, *s3);

  // OOM alloc via INT 21h AH=48h
  e->x86.R_AH = 0x48u;
  e->x86.R_BX = 0xFFFFu;
  dos.handle_int21(e);
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);
  EXT_EQ(e->x86.R_AX, 8u);

  // Invalid free / resize via INT 21h AH=49h / 4Ah
  x86emu_set_seg_register(e, e->x86.R_ES_SEL, 0x0010u);
  e->x86.R_AH = 0x49u;
  dos.handle_int21(e);
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);
  e->x86.R_AH = 0x4Au;
  e->x86.R_BX = 0x0010u;
  dos.handle_int21(e);
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);

  // Grow failure on blocked MCB (*s2 is followed by allocated *s_best)
  x86emu_set_seg_register(e, e->x86.R_ES_SEL, *s2);
  e->x86.R_AH = 0x4Au;
  e->x86.R_BX = 0x0200u;
  dos.handle_int21(e);
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);

  // Free all temp blocks and reset FirstFit
  EXT_TRUE(dos.mcb_free(last_seg));
  EXT_TRUE(dos.mcb_free(*s2));
  EXT_TRUE(dos.mcb_free(*s_best));
  EXT_TRUE(dos.mcb_free(*s4));
  e->x86.R_AX = 0x5801u;
  e->x86.R_BX = 0x0000u;
  dos.handle_int21(e);

  // Console I/O (AH=01,02,06,07,08,09,0A,0B,0C) & INT 16h (00,01,02,03,05,10,11,12)
  dos.clear_keys();
  bool was_poll = false;
  e->x86.R_IP = 0x0200u;
  e->x86.R_AH = 0x00u;
  dos.handle_int16(e, was_poll);
  EXT_TRUE(was_poll);
  EXT_EQ(e->x86.R_IP, 0x01FEu);  // Rewound 2 bytes when empty

  e->x86.R_AH = 0x01u;
  dos.handle_int16(e, was_poll);
  EXT_TRUE(was_poll && (e->x86.R_EFLG & FB_ZF) != 0u);

  // Stuff key via INT 16h AH=05h, peek via AH=11h, pop via AH=10h
  e->x86.R_AH = 0x05u;
  e->x86.R_CL = 'Z';
  e->x86.R_CH = 0x2Cu;
  dos.handle_int16(e, was_poll);
  EXT_EQ(e->x86.R_AL, 0u);
  e->x86.R_AH = 0x11u;
  dos.handle_int16(e, was_poll);
  EXT_EQ(e->x86.R_EFLG & FB_ZF, 0u);
  EXT_EQ(e->x86.R_AL, 'Z');
  e->x86.R_AH = 0x10u;
  dos.handle_int16(e, was_poll);
  EXT_EQ(e->x86.R_AL, 'Z');
  EXT_EQ(e->x86.R_AH, 0x2Cu);

  // Shift flags & typematic & unknown INT 16h
  dos.set_shift_flags(0x03u);
  e->x86.R_AH = 0x02u;
  dos.handle_int16(e, was_poll);
  EXT_EQ(e->x86.R_AL, 0x03u);
  e->x86.R_AH = 0x12u;
  dos.handle_int16(e, was_poll);
  EXT_EQ(e->x86.R_AL, 0x03u);
  e->x86.R_AH = 0x03u;
  dos.handle_int16(e, was_poll);
  e->x86.R_AH = 0x77u;
  dos.handle_int16(e, was_poll);

  // Bad BDA head recovery + ring wraparound
  ext_write_le16(ram + 0x041Au, 0x001Fu);  // misaligned odd head
  ext_write_le16(ram + 0x041Cu, 0x001Fu);
  dos.push_key('A', 0x1Eu);
  EXT_TRUE(dos.bda_has_key());
  ext_write_le16(ram + 0x041Au, 0x003Cu);  // tail end of BDA buffer -> wrap!
  ext_write_le16(ram + 0x041Cu, 0x003Cu);
  dos.push_key('B', 0x30u);
  EXT_EQ(ext_read_le16(ram + 0x041Cu), 0x001Eu);

  // INT 21h console I/O empty and populated
  dos.clear_keys();
  e->x86.R_IP = 0x0200u;
  e->x86.R_AH = 0x01u;
  dos.handle_int21(e);
  EXT_EQ(e->x86.R_IP, 0x01FEu);
  e->x86.R_AH = 0x0Bu;
  dos.handle_int21(e);
  EXT_EQ(e->x86.R_AL, 0x00u);
  e->x86.R_AH = 0x06u;
  e->x86.R_DL = 0xFFu;
  dos.handle_int21(e);
  EXT_TRUE((e->x86.R_EFLG & FB_ZF) != 0u);
  e->x86.R_AH = 0x06u;
  e->x86.R_DL = 'X';
  dos.handle_int21(e);
  EXT_EQ(e->x86.R_AL, 'X');
  e->x86.R_AH = 0x02u;
  e->x86.R_DL = 'Y';
  dos.handle_int21(e);
  EXT_EQ(e->x86.R_AL, 'Y');
  e->x86.R_AH = 0x09u;
  dos.handle_int21(e);
  EXT_EQ(e->x86.R_AL, '$');

  dos.push_key('Q', 0x10u);
  dos.push_key('W', 0x11u);
  e->x86.R_AH = 0x0Bu;
  dos.handle_int21(e);
  EXT_EQ(e->x86.R_AL, 0xFFu);
  e->x86.R_AH = 0x07u;
  dos.handle_int21(e);
  EXT_EQ(e->x86.R_AL, 'Q');
  e->x86.R_AH = 0x06u;
  e->x86.R_DL = 0xFFu;
  dos.handle_int21(e);
  EXT_EQ(e->x86.R_AL, 'W');

  // Buffered input AH=0Ah (empty, zero max_chars, backspace + enter)
  const std::uint16_t scratch_seg = 0x3000u;
  x86emu_set_seg_register(e, e->x86.R_DS_SEL, scratch_seg);
  e->x86.R_DX = 0x0000u;
  ram[(scratch_seg << 4) + 0] = 0u;
  e->x86.R_AH = 0x0Au;
  dos.handle_int21(e);

  ram[(scratch_seg << 4) + 0] = 8u;
  e->x86.R_IP = 0x0200u;
  e->x86.R_AH = 0x0Au;
  dos.handle_int21(e);
  EXT_EQ(e->x86.R_IP, 0x01FEu);

  dos.push_key('H', 0x23u);
  dos.push_key('X', 0x2Du);
  dos.push_key(0x08u, 0x0Eu);  // Backspace removes 'X'
  dos.push_key('I', 0x17u);
  dos.push_key('\r', 0x1Cu);
  e->x86.R_AH = 0x0Au;
  dos.handle_int21(e);
  EXT_EQ(ram[(scratch_seg << 4) + 1], 2u);
  EXT_EQ(ram[(scratch_seg << 4) + 2], 'H');
  EXT_EQ(ram[(scratch_seg << 4) + 3], 'I');
  EXT_EQ(ram[(scratch_seg << 4) + 4], 0x0Du);

  // AH=0Ch flush + subfunction 06h
  dos.push_key('K', 0x25u);
  e->x86.R_AX = 0x0C06u;
  e->x86.R_DL = 0xFFu;
  dos.handle_int21(e);
  EXT_TRUE((e->x86.R_EFLG & FB_ZF) != 0u);

  // Misc INT 21h functions
  e->x86.R_AH = 0x0Du; dos.handle_int21(e);
  e->x86.R_AH = 0x0Eu; e->x86.R_DL = 2u; dos.handle_int21(e);
  EXT_EQ(e->x86.R_AL, 26u);
  e->x86.R_AH = 0x19u; dos.handle_int21(e);
  EXT_EQ(e->x86.R_AL, 2u);
  x86emu_set_seg_register(e, e->x86.R_DS_SEL, 0x3100u);
  e->x86.R_DX = 0x0080u;
  e->x86.R_AH = 0x1Au; dos.handle_int21(e);
  e->x86.R_AH = 0x2Fu; dos.handle_int21(e);
  EXT_EQ(e->x86.R_ES, 0x3100u);
  EXT_EQ(e->x86.R_BX, 0x0080u);
  e->x86.R_AX = 0x2560u; e->x86.R_DX = 0x1234u; dos.handle_int21(e);
  e->x86.R_AX = 0x3560u; dos.handle_int21(e);
  EXT_EQ(e->x86.R_ES, 0x3100u);
  EXT_EQ(e->x86.R_BX, 0x1234u);
  e->x86.R_AH = 0x2Au; dos.handle_int21(e);
  EXT_EQ(e->x86.R_CX, 1995u);
  e->x86.R_AH = 0x2Cu; dos.handle_int21(e);
  dos.set_deterministic_clock(false);
  e->x86.R_AH = 0x2Cu; dos.handle_int21(e);
  dos.set_deterministic_clock(true);
  e->x86.R_AH = 0x30u; dos.handle_int21(e);
  EXT_EQ(e->x86.R_AL, 5u);
  e->x86.R_AX = 0x3300u; dos.handle_int21(e);
  e->x86.R_AX = 0x3306u; dos.handle_int21(e);
  EXT_EQ(e->x86.R_BL, 5u);
  e->x86.R_AH = 0x36u; dos.handle_int21(e);
  EXT_EQ(e->x86.R_CX, 512u);
  x86emu_set_seg_register(e, e->x86.R_DS_SEL, scratch_seg);
  e->x86.R_DX = 0x0100u;
  e->x86.R_AX = 0x3800u; dos.handle_int21(e);
  e->x86.R_AX = 0x38FFu; dos.handle_int21(e);
  e->x86.R_AH = 0x3Bu; dos.handle_int21(e);
  e->x86.R_SI = 0x0140u; e->x86.R_AH = 0x47u; dos.handle_int21(e);
  EXT_EQ(ram[(scratch_seg << 4) + 0x0140u], 0u);
  const std::uint16_t saved_psp = dos.current_psp();
  e->x86.R_AH = 0x50u; e->x86.R_BX = saved_psp; dos.handle_int21(e);
  e->x86.R_AH = 0x51u; dos.handle_int21(e);
  EXT_EQ(e->x86.R_BX, saved_psp);
  e->x86.R_AH = 0x62u; dos.handle_int21(e);
  EXT_EQ(e->x86.R_BX, saved_psp);
  e->x86.R_AX = 0x5700u; dos.handle_int21(e);
  EXT_EQ(e->x86.R_DX, 0x1EEBu);
  e->x86.R_AX = 0x5701u; dos.handle_int21(e);
  e->x86.R_AH = 0x67u; dos.handle_int21(e);
  e->x86.R_AH = 0x99u; dos.handle_int21(e);  // default

  // Device opens (COM1 rejected, EMMXXXX0, NUL), IOCTL, read/write/seek/close
  auto open_str = [&](std::uint8_t ah, std::uint8_t al, std::string_view name) {
    write_guest_str(ram, scratch_seg, 0x0200u, name);
    x86emu_set_seg_register(e, e->x86.R_DS_SEL, scratch_seg);
    e->x86.R_DX = 0x0200u;
    e->x86.R_AH = ah;
    e->x86.R_AL = al;
    e->x86.R_CX = 0u;
    dos.handle_int21(e);
  };

  open_str(0x3Du, 0x00u, "COM1");
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);

  open_str(0x3Du, 0x00u, "EMMXXXX0");
  EXT_EQ(e->x86.R_EFLG & FB_CF, 0u);
  const std::uint16_t h_emm = e->x86.R_AX;
  e->x86.R_BX = h_emm; e->x86.R_AX = 0x4400u; dos.handle_int21(e);
  EXT_EQ(e->x86.R_DX, 0x0080u);
  e->x86.R_BX = h_emm; e->x86.R_AH = 0x3Eu; dos.handle_int21(e);

  open_str(0x3Du, 0x02u, "NUL");
  EXT_EQ(e->x86.R_EFLG & FB_CF, 0u);
  const std::uint16_t h_nul = e->x86.R_AX;
  e->x86.R_BX = h_nul; e->x86.R_CX = 4u; e->x86.R_DX = 0x0300u;
  e->x86.R_AH = 0x3Fu; dos.handle_int21(e);
  EXT_EQ(e->x86.R_AX, 0u);
  e->x86.R_AH = 0x40u; dos.handle_int21(e);
  EXT_EQ(e->x86.R_AX, 4u);
  e->x86.R_AX = 0x4200u; e->x86.R_CX = 0u; e->x86.R_DX = 0u;
  dos.handle_int21(e);
  EXT_EQ(e->x86.R_AX, 0u);
  e->x86.R_AH = 0x3Eu; dos.handle_int21(e);

  // Memory override file: open, read, seek (0/1/2/invalid), IOCTL 06h, unlink
  m.vfs().set_memory_override("MEM.DAT", {'M', 'E', 'M', '1', '2'});
  open_str(0x3Du, 0x00u, "MEM.DAT");
  EXT_EQ(e->x86.R_EFLG & FB_CF, 0u);
  const std::uint16_t h_mem = e->x86.R_AX;
  e->x86.R_BX = h_mem; e->x86.R_AX = 0x4406u; dos.handle_int21(e);
  EXT_EQ(e->x86.R_AL, 0xFFu);
  e->x86.R_BX = h_mem; e->x86.R_CX = 2u; e->x86.R_DX = 0x0300u;
  e->x86.R_AH = 0x3Fu; dos.handle_int21(e);
  EXT_EQ(e->x86.R_AX, 2u);
  e->x86.R_BX = h_mem; e->x86.R_CX = 2u; e->x86.R_AH = 0x40u;
  dos.handle_int21(e);
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);  // RO write -> error 5
  // Seek beg/cur/end/bad
  e->x86.R_BX = h_mem; e->x86.R_CX = 0u; e->x86.R_DX = 1u;
  e->x86.R_AX = 0x4201u; dos.handle_int21(e);
  EXT_EQ(e->x86.R_AX, 3u);
  e->x86.R_CX = 0u; e->x86.R_DX = 0u;
  e->x86.R_AX = 0x4202u; dos.handle_int21(e);
  EXT_EQ(e->x86.R_AX, 5u);
  e->x86.R_AX = 0x4406u; dos.handle_int21(e);
  EXT_EQ(e->x86.R_AL, 0x00u);  // At EOF
  e->x86.R_AX = 0x4200u; e->x86.R_DX = 0u; dos.handle_int21(e);
  e->x86.R_AX = 0x4203u; dos.handle_int21(e);
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);
  e->x86.R_AH = 0x3Eu; dos.handle_int21(e);

  // Unlink memory override + attr check
  open_str(0x43u, 0x00u, "MEM.DAT");
  EXT_EQ(e->x86.R_CX, 0x0020u);
  open_str(0x41u, 0x00u, "MEM.DAT");
  EXT_EQ(e->x86.R_EFLG & FB_CF, 0u);

  // Embedded file open, RO fallback, attributes (AL=00 & AL=01 error)
  open_str(0x3Du, 0x00u, "EMB.DAT");
  EXT_EQ(e->x86.R_EFLG & FB_CF, 0u);
  const std::uint16_t h_emb = e->x86.R_AX;
  e->x86.R_BX = h_emb; e->x86.R_AH = 0x3Eu; dos.handle_int21(e);
  open_str(0x43u, 0x00u, "EMB.DAT");
  EXT_EQ(e->x86.R_CX, 0x0001u);
  open_str(0x43u, 0x00u, "9.RPG");
  EXT_EQ(e->x86.R_CX, 0x0020u);
  open_str(0x43u, 0x01u, "EMB.DAT");
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);
  open_str(0x43u, 0x00u, "MISSING.BIN");
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);

  // Disk file: create, write, write->read switch, read->write switch, seek
  // beg/cur/end, zero-byte truncate, flush (68h/6Ah), IOCTL (00/06/07/08/09),
  // rename (56h), unlink (41h) with open handle auto-close!
  open_str(0x3Cu, 0x00u, "WORK.SAV");
  EXT_EQ(e->x86.R_EFLG & FB_CF, 0u);
  const std::uint16_t h_disk = e->x86.R_AX;
  write_guest_str(ram, scratch_seg, 0x0300u, "ABCDEFGH");
  e->x86.R_BX = h_disk; e->x86.R_CX = 8u; e->x86.R_DX = 0x0300u;
  e->x86.R_AH = 0x40u; dos.handle_int21(e);
  EXT_EQ(e->x86.R_AX, 8u);
  // Immediately SEEK_CUR +0 right after write must report 8 (tellp() sync regression)
  e->x86.R_AX = 0x4201u; e->x86.R_CX = 0u; e->x86.R_DX = 0u;
  dos.handle_int21(e);
  EXT_EQ(e->x86.R_EFLG & FB_CF, 0u);
  EXT_EQ(e->x86.R_AX, 8u);
  EXT_EQ(e->x86.R_DX, 0u);
  // Negative seek before start of file -> CF=1, AX=25; invalid AL=03 -> CF=1
  e->x86.R_AX = 0x4201u; e->x86.R_CX = 0xFFFFu; e->x86.R_DX = 0xFFE0u;  // -32
  dos.handle_int21(e);
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);
  EXT_EQ(e->x86.R_AX, 25u);
  e->x86.R_AX = 0x4203u; e->x86.R_CX = 0u; e->x86.R_DX = 0u;
  dos.handle_int21(e);
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);
  // Seek to 2, read 2 (write -> read), then write 2 (read -> write)
  e->x86.R_AX = 0x4200u; e->x86.R_CX = 0u; e->x86.R_DX = 2u;
  dos.handle_int21(e);
  e->x86.R_CX = 2u; e->x86.R_DX = 0x0320u; e->x86.R_AH = 0x3Fu;
  dos.handle_int21(e);
  EXT_EQ(e->x86.R_AX, 2u);
  e->x86.R_CX = 2u; e->x86.R_DX = 0x0300u; e->x86.R_AH = 0x40u;
  dos.handle_int21(e);
  // Direct write -> read switch without seek
  e->x86.R_CX = 2u; e->x86.R_DX = 0x0320u; e->x86.R_AH = 0x3Fu;
  dos.handle_int21(e);
  // Seek cur & end
  e->x86.R_AX = 0x4201u; e->x86.R_CX = 0u; e->x86.R_DX = 0u; dos.handle_int21(e);
  e->x86.R_AX = 0x4202u; e->x86.R_CX = 0u; e->x86.R_DX = 0u; dos.handle_int21(e);
  // Seek to 4 and zero-byte truncate (CX=0)
  e->x86.R_AX = 0x4200u; e->x86.R_CX = 0u; e->x86.R_DX = 4u; dos.handle_int21(e);
  e->x86.R_CX = 0u; e->x86.R_AH = 0x40u; dos.handle_int21(e);
  EXT_EQ(e->x86.R_AX, 0u);
  // Flush 68h & 6Ah + IOCTLs
  e->x86.R_AH = 0x68u; dos.handle_int21(e);
  e->x86.R_AH = 0x6Au; dos.handle_int21(e);
  e->x86.R_AX = 0x4400u; dos.handle_int21(e);
  EXT_EQ(e->x86.R_DX, 0x0002u);
  e->x86.R_AX = 0x4406u; dos.handle_int21(e);
  e->x86.R_AX = 0x4407u; dos.handle_int21(e);
  e->x86.R_AX = 0x4408u; dos.handle_int21(e);
  e->x86.R_AX = 0x4409u; dos.handle_int21(e);

  // Bad handle error checks (3E/3F/40/42/44/68)
  e->x86.R_BX = 99u;
  for (std::uint16_t ax_bad : {0x3E00u, 0x3F00u, 0x4000u, 0x4200u, 0x4400u,
                               0x4406u, 0x6800u}) {
    e->x86.R_AX = ax_bad;
    dos.handle_int21(e);
    EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);
  }

  // Rename WORK.SAV -> REN.SAV (also auto-closes h_disk!)
  write_guest_str(ram, scratch_seg, 0x0200u, "WORK.SAV");
  write_guest_str(ram, scratch_seg, 0x0240u, "REN.SAV");
  x86emu_set_seg_register(e, e->x86.R_DS_SEL, scratch_seg);
  x86emu_set_seg_register(e, e->x86.R_ES_SEL, scratch_seg);
  e->x86.R_DX = 0x0200u;
  e->x86.R_DI = 0x0240u;
  e->x86.R_AH = 0x56u;
  dos.handle_int21(e);
  EXT_EQ(e->x86.R_EFLG & FB_CF, 0u);
  // Fail rename missing
  e->x86.R_AH = 0x56u;
  dos.handle_int21(e);
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);
  // Rename to an already-existing target must fail (CF=1, AX=5) without overwriting it
  ext_write_bytes(sdir / "EXIST.SAV", {'O', 'K'});
  write_guest_str(ram, scratch_seg, 0x0200u, "REN.SAV");
  write_guest_str(ram, scratch_seg, 0x0240u, "EXIST.SAV");
  e->x86.R_DX = 0x0200u; e->x86.R_DI = 0x0240u;
  e->x86.R_AH = 0x56u; dos.handle_int21(e);
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);
  EXT_EQ(e->x86.R_AX, 5u);
  EXT_TRUE(std::filesystem::exists(sdir / "REN.SAV"));
  // AH=41h (Delete) & AH=56h (Rename) against read-only game_dir file must NEVER mutate game_dir
  open_str(0x41u, 0x00u, "ALPHA.DAT");
  EXT_TRUE(std::filesystem::exists(gdir / "ALPHA.DAT"));
  write_guest_str(ram, scratch_seg, 0x0200u, "ALPHA.DAT");
  write_guest_str(ram, scratch_seg, 0x0240u, "MOVED.DAT");
  e->x86.R_DX = 0x0200u; e->x86.R_DI = 0x0240u;
  e->x86.R_AH = 0x56u; dos.handle_int21(e);
  EXT_TRUE(std::filesystem::exists(gdir / "ALPHA.DAT"));
  // AH=41h on a file present as BOTH memory override and save_dir file removes BOTH
  ext_write_bytes(sdir / "BOTH.SAV", {1, 2});
  m.vfs().set_memory_override("BOTH.SAV", {3, 4});
  open_str(0x41u, 0x00u, "BOTH.SAV");
  EXT_EQ(e->x86.R_EFLG & FB_CF, 0u);
  EXT_TRUE(!m.vfs().resolve_memory_override("BOTH.SAV").has_value());
  EXT_TRUE(!std::filesystem::exists(sdir / "BOTH.SAV"));
  // MCB 16-bit wrap guard
  std::uint16_t max_free_out = 0;
  EXT_TRUE(!dos.mcb_alloc(0xFFFFu, saved_psp, &max_free_out).has_value());
  EXT_TRUE(!dos.mcb_free(0xFFFFu));
  EXT_TRUE(!dos.mcb_resize(0xFFFFu, 0xFFFFu));

  // Extended open (AH=6Ch): all branches (fail-exists, open, truncate, fail-missing, create)
  write_guest_str(ram, scratch_seg, 0x0260u, "REN.SAV");
  x86emu_set_seg_register(e, e->x86.R_DS_SEL, scratch_seg);
  e->x86.R_SI = 0x0260u; e->x86.R_BX = 2u; e->x86.R_DX = 0x0010u;  // low=0 -> fail 80
  e->x86.R_AH = 0x6Cu; dos.handle_int21(e);
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);
  EXT_EQ(e->x86.R_AX, 80u);
  e->x86.R_DX = 0x0011u; e->x86.R_AH = 0x6Cu; dos.handle_int21(e);  // open
  EXT_EQ(e->x86.R_CX, 1u);
  e->x86.R_BX = e->x86.R_AX; e->x86.R_AH = 0x3Eu; dos.handle_int21(e);
  e->x86.R_BX = 2u; e->x86.R_DX = 0x0012u; e->x86.R_AH = 0x6Cu; dos.handle_int21(e);  // trunc
  EXT_EQ(e->x86.R_CX, 3u);
  e->x86.R_BX = e->x86.R_AX; e->x86.R_AH = 0x3Eu; dos.handle_int21(e);

  write_guest_str(ram, scratch_seg, 0x0260u, "NEWEXT.SAV");
  e->x86.R_SI = 0x0260u; e->x86.R_BX = 2u; e->x86.R_DX = 0x0001u;  // high=0 -> fail 2
  e->x86.R_AH = 0x6Cu; dos.handle_int21(e);
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);
  e->x86.R_DX = 0x0011u; e->x86.R_AH = 0x6Cu; dos.handle_int21(e);  // create
  EXT_EQ(e->x86.R_CX, 2u);
  // Keep NEWEXT.SAV open and unlink it to hit close_handles_for_host_path
  open_str(0x41u, 0x00u, "NEWEXT.SAV");
  EXT_EQ(e->x86.R_EFLG & FB_CF, 0u);
  open_str(0x41u, 0x00u, "NEWEXT.SAV");  // Already gone -> fail 2
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);

  // FindFirst (4Eh) / FindNext (4Fh) including exhaustion and 65-DTA eviction
  open_str(0x4Eu, 0x00u, "*.DAT");
  EXT_EQ(e->x86.R_EFLG & FB_CF, 0u);
  int found_dat = 1;
  while (true) {
    e->x86.R_AH = 0x4Fu;
    dos.handle_int21(e);
    if ((e->x86.R_EFLG & FB_CF) != 0u) break;
    ++found_dat;
  }
  EXT_TRUE(found_dat >= 3);
  open_str(0x4Eu, 0x00u, "*.NOPE");
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);

  for (int i = 0; i < 66; ++i) {
    x86emu_set_seg_register(e, e->x86.R_DS_SEL, 0x3200u);
    e->x86.R_DX = static_cast<std::uint16_t>(i * 0x40u);
    e->x86.R_AH = 0x1Au;
    dos.handle_int21(e);
    open_str(0x4Eu, 0x00u, "ALPHA.DAT");
  }

  // EXEC (4Bh): invalid AL=1, missing EXE, bad reloc EXE, short EXE, valid COM
  // (INT 20h), valid TSR (AH=31h), valid MZ EXE (reloc + AH=4Ch + AH=4Dh)!
  auto run_exec = [&](std::uint8_t al, std::string_view prog) {
    write_guest_str(ram, scratch_seg, 0x0400u, prog);
    const std::uint32_t pb = (static_cast<std::uint32_t>(scratch_seg) << 4) + 0x0440u;
    const std::uint32_t tail = (static_cast<std::uint32_t>(scratch_seg) << 4) + 0x0460u;
    ram[tail + 0] = 2u;
    ram[tail + 1] = ' ';
    ram[tail + 2] = '1';
    ram[tail + 3] = '\r';
    ext_write_le16(ram + pb + 0u, 0u);
    ext_write_le16(ram + pb + 2u, 0x0460u);
    ext_write_le16(ram + pb + 4u, scratch_seg);
    x86emu_set_seg_register(e, e->x86.R_DS_SEL, scratch_seg);
    x86emu_set_seg_register(e, e->x86.R_ES_SEL, scratch_seg);
    e->x86.R_DX = 0x0400u;
    e->x86.R_BX = 0x0440u;
    e->x86.R_AX = static_cast<std::uint16_t>(0x4B00u | al);
    dos.handle_int21(e);
  };

  run_exec(0x01u, "CHILD.COM");
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);
  run_exec(0x00u, "NOPE.EXE");
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);
  run_exec(0x00u, "SHORT.EXE");
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);
  run_exec(0x00u, "BADREL.EXE");
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);
  run_exec(0x00u, "EMPTY.EXE");
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);
  run_exec(0x00u, "ZCP.EXE");
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);
  run_exec(0x00u, "BIGHDR.EXE");
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);
  run_exec(0x00u, "BIG.COM");
  EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);

  // Valid COM child -> runs INT 20h -> returns cleanly to parent!
  run_exec(0x00u, "CHILD.COM");
  EXT_EQ(e->x86.R_EFLG & FB_CF, 0u);
  m.step_instructions(5);
  EXT_EQ(dos.current_psp(), saved_psp);

  // Valid TSR child -> runs AH=31h -> returns to parent with return code 0x0305
  run_exec(0x00u, "TSR.COM");
  EXT_EQ(e->x86.R_EFLG & FB_CF, 0u);
  m.step_instructions(10);
  EXT_EQ(dos.current_psp(), saved_psp);
  e->x86.R_AH = 0x4Du;
  dos.handle_int21(e);
  EXT_EQ(e->x86.R_AX, 0x0305u);

  // Valid MZ EXE child with relocation -> exits with 0x37 -> AH=4Dh returns 0x37
  run_exec(0x00u, "CHILD.EXE");
  EXT_EQ(e->x86.R_EFLG & FB_CF, 0u);
  m.step_instructions(10);
  EXT_EQ(dos.current_psp(), saved_psp);
  e->x86.R_AH = 0x4Du;
  dos.handle_int21(e);
  EXT_EQ(e->x86.R_AX, 0x0037u);

  // Terminate root process via AH=00h
  e->x86.R_AH = 0x00u;
  dos.handle_int21(e);
  EXT_TRUE(dos.program_exited());
}

// ============================================================================
// 2. Exhaustive LIM EMS 4.0 INT 67h tests
// ============================================================================
void test_ems_comprehensive() {
  using namespace pal;

  X86Machine m;
  auto* e = m.emu();
  auto* ram = m.guest_ram();
  auto& ems = m.ems();

  // 46h version, 4Bh handle count, 43h error cases
  e->x86.R_AH = 0x46u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x00u);
  EXT_EQ(e->x86.R_AL, 0x40u);
  e->x86.R_AH = 0x4Bu; ems.handle_int67(e);
  EXT_EQ(e->x86.R_BX, 1u);  // Handle 0 reserved

  e->x86.R_AH = 0x43u; e->x86.R_BX = 0u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x89u);
  e->x86.R_AH = 0x43u; e->x86.R_BX = 300u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x88u);

  // Exhaust all 63 user handles -> 85h, then free them
  std::vector<std::uint16_t> allocs;
  for (int i = 0; i < 63; ++i) {
    e->x86.R_AH = 0x43u; e->x86.R_BX = 1u; ems.handle_int67(e);
    EXT_EQ(e->x86.R_AH, 0x00u);
    allocs.push_back(e->x86.R_DX);
  }
  e->x86.R_AH = 0x43u; e->x86.R_BX = 1u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x85u);
  for (std::uint16_t h : allocs) {
    e->x86.R_AH = 0x45u; e->x86.R_DX = h; ems.handle_int67(e);
    EXT_EQ(e->x86.R_AH, 0x00u);
  }
  EXT_EQ(ems.free_pages(), EmsManager::kTotalLogicalPages);

  // Allocate h1 (4 pages) and h2 (2 pages)
  e->x86.R_AH = 0x43u; e->x86.R_BX = 4u; ems.handle_int67(e);
  const std::uint16_t h1 = e->x86.R_DX;
  e->x86.R_AH = 0x43u; e->x86.R_BX = 2u; ems.handle_int67(e);
  const std::uint16_t h2 = e->x86.R_DX;

  // 44h map errors & unmap 0xFFFF
  e->x86.R_AX = 0x4404u; e->x86.R_DX = h1; e->x86.R_BX = 0u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x8Bu);
  e->x86.R_AX = 0x4400u; e->x86.R_DX = 99u; e->x86.R_BX = 0u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x83u);
  e->x86.R_AX = 0x4400u; e->x86.R_DX = h1; e->x86.R_BX = 9u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x8Au);
  e->x86.R_AX = 0x4400u; e->x86.R_DX = h1; e->x86.R_BX = 0u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x00u);
  e->x86.R_AX = 0x4400u; e->x86.R_DX = h1; e->x86.R_BX = 0xFFFFu; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x00u);

  // 47h/48h double save (8Dh), restore without save (8Eu), invalid handle (83h)
  e->x86.R_AH = 0x47u; e->x86.R_DX = 99u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x83u);
  e->x86.R_AH = 0x47u; e->x86.R_DX = h1; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x00u);
  e->x86.R_AH = 0x47u; e->x86.R_DX = h1; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x8Du);
  e->x86.R_AH = 0x48u; e->x86.R_DX = h1; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x00u);
  e->x86.R_AH = 0x48u; e->x86.R_DX = h1; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x8Eu);
  e->x86.R_AH = 0x48u; e->x86.R_DX = 99u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x83u);

  // 4Ch / 4Dh / 52h / 53h / 58h / default
  e->x86.R_AH = 0x4Cu; e->x86.R_DX = h1; ems.handle_int67(e);
  EXT_EQ(e->x86.R_BX, 4u);
  e->x86.R_AH = 0x4Cu; e->x86.R_DX = 99u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x83u);

  x86emu_set_seg_register(e, e->x86.R_ES_SEL, 0x2000u);
  x86emu_set_seg_register(e, e->x86.R_DS_SEL, 0x2000u);
  e->x86.R_DI = 0x0000u;
  e->x86.R_AH = 0x4Du; ems.handle_int67(e);
  EXT_EQ(e->x86.R_BX, 3u);

  // 4Eh page map save/restore/get+set/size/corrupt/invalid
  e->x86.R_AX = 0x4E03u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AL, 16u);
  e->x86.R_AX = 0x4E04u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x8Fu);
  e->x86.R_AX = 0x4400u; e->x86.R_DX = h1; e->x86.R_BX = 0u; ems.handle_int67(e);
  e->x86.R_DI = 0x0100u; e->x86.R_AX = 0x4E00u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x00u);
  e->x86.R_SI = 0x0100u; e->x86.R_DI = 0x0120u; e->x86.R_AX = 0x4E02u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x00u);
  e->x86.R_SI = 0x0120u; e->x86.R_AX = 0x4E01u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x00u);
  ext_write_le32(ram + 0x20140u, 250u);  // Unallocated pool page -> A3h
  e->x86.R_SI = 0x0140u; e->x86.R_AX = 0x4E01u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0xA3u);

  // 50h map multiple (AL=00 slot, AL=01 segment, + errors)
  ext_write_le16(ram + 0x20200u, 0u);
  ext_write_le16(ram + 0x20202u, 0u);
  ext_write_le16(ram + 0x20204u, 1u);
  ext_write_le16(ram + 0x20206u, 1u);
  e->x86.R_SI = 0x0200u; e->x86.R_CX = 2u; e->x86.R_DX = h1;
  e->x86.R_AX = 0x5000u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x00u);

  ext_write_le16(ram + 0x20202u, 0xD000u);
  ext_write_le16(ram + 0x20206u, 0xD400u);
  e->x86.R_AX = 0x5001u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x00u);
  // Error paths in 50h
  e->x86.R_AX = 0x5002u; ems.handle_int67(e); EXT_EQ(e->x86.R_AH, 0x8Fu);
  e->x86.R_AX = 0x5000u; e->x86.R_DX = 99u; ems.handle_int67(e); EXT_EQ(e->x86.R_AH, 0x83u);
  e->x86.R_DX = h1; e->x86.R_CX = 1u;
  ext_write_le16(ram + 0x20202u, 9u);
  e->x86.R_AX = 0x5000u; ems.handle_int67(e); EXT_EQ(e->x86.R_AH, 0x8Bu);
  ext_write_le16(ram + 0x20202u, 0xD100u);
  e->x86.R_AX = 0x5001u; ems.handle_int67(e); EXT_EQ(e->x86.R_AH, 0x8Bu);
  ext_write_le16(ram + 0x20202u, 0xE000u);
  e->x86.R_AX = 0x5001u; ems.handle_int67(e); EXT_EQ(e->x86.R_AH, 0x8Bu);
  ext_write_le16(ram + 0x20200u, 99u);
  ext_write_le16(ram + 0x20202u, 0xD000u);
  e->x86.R_AX = 0x5001u; ems.handle_int67(e); EXT_EQ(e->x86.R_AH, 0x8Au);
  // 50h atomic pre-validation: valid entry 0 + invalid entry 1 must NOT mutate slot 0!
  ram[0xD0000u] = 0xA5u;  // Marker on h1 logical page 0 (currently mapped at slot 0)
  ext_write_le16(ram + 0x20200u, 2u);  // Entry 0: valid logical page 2 -> slot 0
  ext_write_le16(ram + 0x20202u, 0u);
  ext_write_le16(ram + 0x20204u, 99u); // Entry 1: invalid logical page 99 -> slot 1
  ext_write_le16(ram + 0x20206u, 1u);
  e->x86.R_SI = 0x0200u; e->x86.R_CX = 2u; e->x86.R_DX = h1;
  e->x86.R_AX = 0x5000u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x8Au);
  EXT_EQ(ram[0xD0000u], 0xA5u);  // Slot 0 untouched!

  // 52h, 53h, 58h, unknown
  e->x86.R_AX = 0x5200u; ems.handle_int67(e); EXT_EQ(e->x86.R_AH, 0x00u);
  e->x86.R_AX = 0x5201u; e->x86.R_BL = 0u; ems.handle_int67(e); EXT_EQ(e->x86.R_AH, 0x00u);
  e->x86.R_AX = 0x5201u; e->x86.R_BL = 1u; ems.handle_int67(e); EXT_EQ(e->x86.R_AH, 0x91u);

  std::memcpy(ram + 0x20300u, "PAL_EMS!", 8);
  e->x86.R_SI = 0x0300u; e->x86.R_DX = h1; e->x86.R_AX = 0x5301u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x00u);
  e->x86.R_DI = 0x0310u; e->x86.R_AX = 0x5300u; ems.handle_int67(e);
  EXT_EQ(std::memcmp(ram + 0x20310u, "PAL_EMS!", 8), 0);
  e->x86.R_AX = 0x5302u; ems.handle_int67(e); EXT_EQ(e->x86.R_AH, 0x8Fu);
  e->x86.R_DX = 99u; e->x86.R_AX = 0x5300u; ems.handle_int67(e); EXT_EQ(e->x86.R_AH, 0x83u);

  e->x86.R_DI = 0x0340u; e->x86.R_AX = 0x5800u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_CX, 4u);
  e->x86.R_AX = 0x5801u; ems.handle_int67(e); EXT_EQ(e->x86.R_AH, 0x00u);
  e->x86.R_AX = 0x5802u; ems.handle_int67(e); EXT_EQ(e->x86.R_AH, 0x8Fu);
  e->x86.R_AH = 0x70u; ems.handle_int67(e); EXT_EQ(e->x86.R_AH, 0x84u);

  // 57h move/exchange across all 4 region pairs + overlaps + errors
  auto call_57 = [&](std::uint8_t al, std::uint32_t len, std::uint8_t st,
                     std::uint16_t sh, std::uint16_t soff, std::uint16_t sseg,
                     std::uint8_t dt, std::uint16_t dh, std::uint16_t doff,
                     std::uint16_t dseg) -> std::uint8_t {
    std::uint8_t* d = ram + 0x20400u;
    ext_write_le32(d + 0x00u, len);
    d[0x04u] = st;
    ext_write_le16(d + 0x05u, sh);
    ext_write_le16(d + 0x07u, soff);
    ext_write_le16(d + 0x09u, sseg);
    d[0x0Bu] = dt;
    ext_write_le16(d + 0x0Cu, dh);
    ext_write_le16(d + 0x0Eu, doff);
    ext_write_le16(d + 0x10u, dseg);
    x86emu_set_seg_register(e, e->x86.R_DS_SEL, 0x2000u);
    e->x86.R_SI = 0x0400u;
    e->x86.R_AX = static_cast<std::uint16_t>(0x5700u | al);
    ems.handle_int67(e);
    return e->x86.R_AH;
  };

  for (int i = 0; i < 64; ++i) ram[0x21000u + i] = static_cast<std::uint8_t>(i + 1);
  // Error codes
  EXT_EQ(call_57(2u, 16u, 0, 0, 0, 0x2100u, 0, 0, 0, 0x2200u), 0x8Fu);
  EXT_EQ(call_57(0u, 0u, 0, 0, 0, 0x2100u, 0, 0, 0, 0x2200u), 0x00u);
  EXT_EQ(call_57(0u, 0x100004u, 0, 0, 0, 0x2100u, 0, 0, 0, 0x2200u), 0x96u);
  EXT_EQ(call_57(0u, 16u, 2, 0, 0, 0x2100u, 0, 0, 0, 0x2200u), 0x98u);
  EXT_EQ(call_57(0u, 64u, 0, 0, 0xFFE0u, 0xFFFFu, 0, 0, 0, 0x2200u), 0xA2u);
  EXT_EQ(call_57(0u, 16u, 1, 99u, 0, 0, 0, 0, 0, 0x2200u), 0x83u);
  EXT_EQ(call_57(0u, 16u, 1, h1, 16384u, 0, 0, 0, 0, 0x2200u), 0x95u);
  EXT_EQ(call_57(0u, 16u, 1, h1, 16380u, 3u, 0, 0, 0, 0x2200u), 0x93u);

  // Conv <-> Conv (disjoint + payload verification + overlap move 92h + overlap exchange 97h)
  for (int i = 0; i < 32; ++i) {
    ram[0x21000u + i] = static_cast<std::uint8_t>(0x10u + i);
    ram[0x22000u + i] = static_cast<std::uint8_t>(0x80u + i);
  }
  EXT_EQ(call_57(0u, 32u, 0, 0, 0, 0x2100u, 0, 0, 0, 0x2200u), 0x00u);
  for (int i = 0; i < 32; ++i) {
    EXT_EQ(ram[0x22000u + i], static_cast<std::uint8_t>(0x10u + i));
  }
  for (int i = 0; i < 32; ++i) ram[0x22000u + i] = static_cast<std::uint8_t>(0x90u + i);
  EXT_EQ(call_57(1u, 32u, 0, 0, 0, 0x2100u, 0, 0, 0, 0x2200u), 0x00u);
  for (int i = 0; i < 32; ++i) {
    EXT_EQ(ram[0x21000u + i], static_cast<std::uint8_t>(0x90u + i));
    EXT_EQ(ram[0x22000u + i], static_cast<std::uint8_t>(0x10u + i));
  }
  EXT_EQ(call_57(0u, 32u, 0, 0, 0, 0x2100u, 0, 0, 16u, 0x2100u), 0x92u);
  EXT_EQ(call_57(1u, 32u, 0, 0, 0, 0x2100u, 0, 0, 16u, 0x2100u), 0x97u);

  // Conv -> EMS (crossing 16 KB page boundary!) -> EMS -> Conv + payload verify + EMS overlap
  for (int i = 0; i < 32; ++i) {
    ram[0x21000u + i] = static_cast<std::uint8_t>(0x40u + i);
    ram[0x23000u + i] = 0xEEu;
  }
  EXT_EQ(call_57(0u, 32u, 0, 0, 0, 0x2100u, 1, h1, 16370u, 0), 0x00u);
  EXT_EQ(call_57(0u, 32u, 1, h1, 16370u, 0, 1, h2, 16370u, 0), 0x00u);
  EXT_EQ(call_57(0u, 32u, 1, h1, 0, 0, 1, h1, 16u, 0), 0x92u);
  EXT_EQ(call_57(1u, 32u, 1, h1, 0, 0, 1, h1, 16u, 0), 0x97u);
  EXT_EQ(call_57(1u, 32u, 1, h2, 16370u, 0, 0, 0, 0, 0x2300u), 0x00u);
  for (int i = 0; i < 32; ++i) {
    EXT_EQ(ram[0x23000u + i], static_cast<std::uint8_t>(0x40u + i));
  }

  // Page-frame (0xD000) <-> mapped EMS overlap detection (both directions!)
  // plus conv <-> conv page-frame aliasing (same pool page mapped into slot 0 and slot 1)
  e->x86.R_AX = 0x4400u; e->x86.R_DX = h1; e->x86.R_BX = 0u; ems.handle_int67(e);
  e->x86.R_AX = 0x4401u; e->x86.R_DX = h1; e->x86.R_BX = 0u; ems.handle_int67(e);
  EXT_EQ(call_57(0u, 32u, 0, 0, 0, 0xD000u, 1, h1, 16u, 0), 0x92u);
  EXT_EQ(call_57(1u, 32u, 1, h1, 16u, 0, 0, 0, 0, 0xD000u), 0x97u);
  EXT_EQ(call_57(0u, 32u, 0, 0, 0, 0xD000u, 0, 0, 16u, 0xD400u), 0x92u);
  EXT_EQ(call_57(1u, 32u, 0, 0, 0, 0xD000u, 0, 0, 16u, 0xD400u), 0x97u);
  // Non-overlapping page-frame vs different handle h2
  EXT_EQ(call_57(0u, 32u, 0, 0, 0, 0xD000u, 1, h2, 0, 0), 0x00u);

  // Per-PSP handle ownership, invalid dealloc 0, TSR watermark + reset_above_tsr
  e->x86.R_AH = 0x45u; e->x86.R_DX = 0u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x83u);
  // Free h2 (keep h1 as TSR), test per-PSP allocation & free_handles_owned_by
  e->x86.R_AH = 0x45u; e->x86.R_DX = h2; ems.handle_int67(e);
  ems.set_current_psp(0x1111u);
  e->x86.R_AH = 0x43u; e->x86.R_BX = 2u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x00u);
  const std::uint16_t hp_a = e->x86.R_DX;
  ems.set_current_psp(0x2222u);
  e->x86.R_AH = 0x43u; e->x86.R_BX = 3u; ems.handle_int67(e);
  EXT_EQ(e->x86.R_AH, 0x00u);
  ems.free_handles_owned_by(0x2222u);
  EXT_EQ(ems.free_pages(), EmsManager::kTotalLogicalPages - 6u);
  ems.mark_tsr_watermark();
  ems.set_current_psp(0x3333u);
  e->x86.R_AH = 0x43u; e->x86.R_BX = 3u; ems.handle_int67(e);
  ems.reset_above_tsr();
  EXT_EQ(ems.free_pages(), EmsManager::kTotalLogicalPages - 6u);
  e->x86.R_AH = 0x45u; e->x86.R_DX = hp_a; ems.handle_int67(e);
  e->x86.R_AH = 0x45u; e->x86.R_DX = h1; ems.handle_int67(e);
  EXT_EQ(ems.free_pages(), EmsManager::kTotalLogicalPages);
}

// ============================================================================
// 3. Machine, Audio, Video, XMS, Keyboard, Mouse exhaustive tests
// ============================================================================
void test_machine_audio_video_xms_comprehensive() {
  using namespace pal;

  // Guest yield reason names
  EXT_EQ(std::string(guest_yield_reason_name(GuestYieldReason::None)), "none");
  EXT_EQ(std::string(guest_yield_reason_name(GuestYieldReason::Budget)), "budget");
  EXT_EQ(std::string(guest_yield_reason_name(GuestYieldReason::Idle)), "idle");
  EXT_EQ(std::string(guest_yield_reason_name(GuestYieldReason::Stalled)), "stalled");
  EXT_EQ(std::string(guest_yield_reason_name(GuestYieldReason::Exited)), "exited");

  // XmsManager error paths + XMS 3.0 (88h/89h/8Eh/8Fh) + EMB helpers
  {
    X86Machine xm;
    auto* e = xm.emu();
    auto& xms = xm.xms();
    EXT_TRUE(!xms.handle_int2f(nullptr));
    xms.handle_xms_call(nullptr);
    // Double HMA request / double release
    e->x86.R_AH = 0x01u; xms.handle_xms_call(e); EXT_EQ(e->x86.R_AX, 1u);
    e->x86.R_AH = 0x01u; xms.handle_xms_call(e); EXT_EQ(e->x86.R_BL, 0x91u);
    e->x86.R_AH = 0x02u; xms.handle_xms_call(e); EXT_EQ(e->x86.R_AX, 1u);
    e->x86.R_AH = 0x02u; xms.handle_xms_call(e); EXT_EQ(e->x86.R_BL, 0x93u);
    // XMS 3.0 88h / 89h / 8Eh / 8Fh + OOM + invalid handle + locked errors
    e->x86.R_AH = 0x88u; xms.handle_xms_call(e); EXT_EQ(e->x86.R_EAX, 16384u);
    e->x86.R_AH = 0x89u; e->x86.R_EDX = 99999u; xms.handle_xms_call(e);
    EXT_EQ(e->x86.R_BL, 0xA0u);
    e->x86.R_AH = 0x89u; e->x86.R_EDX = 16u; xms.handle_xms_call(e);
    EXT_EQ(e->x86.R_AX, 1u);
    const std::uint16_t h = e->x86.R_DX;
    EXT_EQ(xms.mutable_emb(h).size(), 16u * 1024u);
    EXT_EQ(xms.emb(h).size(), 16u * 1024u);
    EXT_TRUE(xms.mutable_emb(999u).empty());
    EXT_TRUE(xms.emb(999u).empty());
    int emb_seen = 0;
    xms.for_each_emb([&](std::uint16_t, std::span<std::uint8_t>) { ++emb_seen; });
    EXT_EQ(emb_seen, 1);

    e->x86.R_AH = 0x8Eu; e->x86.R_DX = h; xms.handle_xms_call(e);
    EXT_EQ(e->x86.R_EDX, 16u);
    e->x86.R_AH = 0x8Fu; e->x86.R_DX = h; e->x86.R_EBX = 32u; xms.handle_xms_call(e);
    EXT_EQ(e->x86.R_AX, 1u);
    e->x86.R_AH = 0x8Fu; e->x86.R_DX = h; e->x86.R_EBX = 99999u; xms.handle_xms_call(e);
    EXT_EQ(e->x86.R_BL, 0xA0u);
    // Lock/unlock/free/realloc error cases
    e->x86.R_AH = 0x0Du; e->x86.R_DX = h; xms.handle_xms_call(e);
    EXT_EQ(e->x86.R_BL, 0xAAu);  // Not locked
    e->x86.R_AH = 0x0Cu; e->x86.R_DX = h; xms.handle_xms_call(e);
    e->x86.R_AH = 0x0Au; e->x86.R_DX = h; xms.handle_xms_call(e);
    EXT_EQ(e->x86.R_BL, 0xABu);  // Locked
    e->x86.R_AH = 0x0Fu; e->x86.R_DX = h; e->x86.R_BX = 8u; xms.handle_xms_call(e);
    EXT_EQ(e->x86.R_BL, 0xABu);
    for (int i = 0; i < 254; ++i) {
      e->x86.R_AH = 0x0Cu; e->x86.R_DX = h; xms.handle_xms_call(e);
    }
    e->x86.R_AH = 0x0Cu; e->x86.R_DX = h; xms.handle_xms_call(e);
    EXT_EQ(e->x86.R_BL, 0xACu);  // Lock count overflow
    // Invalid handle checks
    for (std::uint8_t ah : {0x0Au, 0x0Cu, 0x0Du, 0x0Eu, 0x0Fu}) {
      e->x86.R_AH = ah; e->x86.R_DX = 99u; xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_BL, 0xA2u);
    }
    e->x86.R_AH = 0x55u; xms.handle_xms_call(e);
    EXT_EQ(e->x86.R_BL, 0x80u);

    // Move 0Bh error paths
    auto move_x = [&](std::uint32_t len, std::uint16_t sh, std::uint32_t soff,
                      std::uint16_t dh, std::uint32_t doff) -> std::uint8_t {
      std::uint8_t* p = xm.guest_ram() + 0x22000u;
      ext_write_le32(p + 0, len);
      ext_write_le16(p + 4, sh);
      ext_write_le32(p + 6, soff);
      ext_write_le16(p + 10, dh);
      ext_write_le32(p + 12, doff);
      x86emu_set_seg_register(e, e->x86.R_DS_SEL, 0x2200u);
      e->x86.R_SI = 0u;
      e->x86.R_AH = 0x0Bu;
      xms.handle_xms_call(e);
      return e->x86.R_BL;
    };
    EXT_EQ(move_x(0u, 0, 0, 0, 0), 0x00u);
    EXT_EQ(move_x(3u, 0, 0, 0, 0), 0xA7u);
    EXT_EQ(move_x(4u, 99u, 0, h, 0), 0xA3u);
    EXT_EQ(move_x(4u, h, 0xFFFFFFu, h, 0), 0xA4u);
    EXT_EQ(move_x(32u, 0u, 0xFFFFFFFFu, h, 0), 0xA4u);
    EXT_EQ(move_x(4u, h, 0, 99u, 0), 0xA5u);
    EXT_EQ(move_x(4u, h, 0, h, 0xFFFFFFu), 0xA6u);
    EXT_EQ(move_x(32u, h, 0, 0u, 0xFFFFFFFFu), 0xA6u);
    // uint32 offset+len wrap guard & same-handle overlapping EMB move data integrity
    EXT_EQ(move_x(32u, h, 0xFFFFFFF0u, h, 0u), 0xA4u);
    {
      auto buf = xms.mutable_emb(h);
      for (std::size_t i = 0; i < 32u; ++i) buf[i] = static_cast<std::uint8_t>(0x20u + i);
      EXT_EQ(move_x(16u, h, 0u, h, 8u), 0x00u);  // Forward overlap (src < dst)
      for (std::size_t i = 0; i < 16u; ++i) {
        EXT_EQ(buf[8u + i], static_cast<std::uint8_t>(0x20u + i));
      }
      EXT_EQ(move_x(16u, h, 8u, h, 4u), 0x00u);  // Backward overlap (src > dst)
      for (std::size_t i = 0; i < 16u; ++i) {
        EXT_EQ(buf[4u + i], static_cast<std::uint8_t>(0x20u + i));
      }
    }
    // Nested local A20 refcount (AH=05h twice -> first AH=06h keeps A20 on -> second turns off)
    e->x86.R_AH = 0x05u; xms.handle_xms_call(e); EXT_TRUE(xms.a20_enabled());
    e->x86.R_AH = 0x05u; xms.handle_xms_call(e); EXT_TRUE(xms.a20_enabled());
    e->x86.R_AH = 0x06u; xms.handle_xms_call(e); EXT_TRUE(xms.a20_enabled());
    e->x86.R_AH = 0x06u; xms.handle_xms_call(e); EXT_TRUE(!xms.a20_enabled());

    // MouseHle hide callback regression (0->1 on AX=0002h and AX=0010h)
    {
      int cb_count = 0;
      bool last_vis = false;
      xm.mouse().set_cursor_callback([&](const DosCursorShape&, bool vis) {
        ++cb_count;
        last_vis = vis;
      });
      bool wp = false;
      e->x86.R_AX = 0x0001u; xm.mouse().handle_int33(e, wp);  // Show: -1 -> 0
      EXT_EQ(cb_count, 1);
      EXT_TRUE(last_vis);
      e->x86.R_AX = 0x0002u; xm.mouse().handle_int33(e, wp);  // Hide: 0 -> -1
      EXT_EQ(cb_count, 2);
      EXT_TRUE(!last_vis);
      e->x86.R_AX = 0x0002u; xm.mouse().handle_int33(e, wp);  // Already hidden: no dup cb
      EXT_EQ(cb_count, 2);
      e->x86.R_AX = 0x0001u; xm.mouse().handle_int33(e, wp);  // -2 -> -1
      EXT_EQ(cb_count, 2);
      e->x86.R_AX = 0x0001u; xm.mouse().handle_int33(e, wp);  // -1 -> 0 (visible)
      EXT_EQ(cb_count, 3);
      EXT_TRUE(last_vis);
      e->x86.R_AX = 0x0010u; xm.mouse().handle_int33(e, wp);  // Conditional hide -> hidden
      EXT_EQ(cb_count, 4);
      EXT_TRUE(!last_vis);
    }

    // Handle exhaustion (64 handles)
    xms.reset();
    for (int i = 0; i < XmsManager::kMaxHandles; ++i) {
      e->x86.R_AH = 0x09u; e->x86.R_DX = 1u; xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 1u);
    }
    e->x86.R_AH = 0x09u; e->x86.R_DX = 1u; xms.handle_xms_call(e);
    EXT_EQ(e->x86.R_BL, 0xA1u);
  }

  // Keyboard8042 port writes, overflow & reset
  {
    Keyboard8042 kbd;
    kbd.port_out8(0x0060u, 0xEEu);
    EXT_EQ(kbd.port_in8(0x0060u), 0xEEu);
    kbd.port_out8(0x0060u, 0xEDu);
    EXT_EQ(kbd.port_in8(0x0060u), 0xFAu);
    kbd.port_out8(0x0064u, 0xAAu);
    EXT_EQ(kbd.port_in8(0x0060u), 0x55u);
    EXT_EQ(kbd.port_in8(0x0065u), 0xFFu);
    kbd.push_scancode(0u, true);  // ignored
    for (int i = 0; i < 140; ++i) kbd.push_scancode(0x1Eu, true);
    kbd.reset();
    std::uint8_t dummy = 0u;
    EXT_TRUE(!kbd.pop_for_irq1(dummy));
  }

  // MouseHle remaining INT 33h functions (0005/0006 invalid btn, 0007/0008, 0009, 000B, 0010, default)
  {
    X86Machine mm;
    auto* e = mm.emu();
    auto& mouse = mm.mouse();
    bool poll = false;
    mouse.set_button(-1, true);
    mouse.set_button(5, true);
    e->x86.R_AX = 0x0005u; e->x86.R_BX = 9u; mouse.handle_int33(e, poll);
    EXT_EQ(e->x86.R_BX, 0u);
    e->x86.R_AX = 0x0006u; e->x86.R_BX = 9u; mouse.handle_int33(e, poll);
    EXT_EQ(e->x86.R_BX, 0u);
    // Bounds with swapped lo > hi
    e->x86.R_AX = 0x0007u; e->x86.R_CX = 400u; e->x86.R_DX = 100u;
    mouse.handle_int33(e, poll);
    e->x86.R_AX = 0x0008u; e->x86.R_CX = 150u; e->x86.R_DX = 20u;
    mouse.handle_int33(e, poll);
    // Custom 16x16 cursor (0009h)
    for (unsigned r = 0; r < 16u; ++r) {
      ext_write_le16(mm.guest_ram() + 0x20000u + r * 2u, 0xFFFFu);
      ext_write_le16(mm.guest_ram() + 0x20020u + r * 2u, 0xFFFFu);
    }
    x86emu_set_seg_register(e, e->x86.R_ES_SEL, 0x2000u);
    e->x86.R_DX = 0u; e->x86.R_BX = 4u; e->x86.R_CX = 5u; e->x86.R_AX = 0x0009u;
    mouse.handle_int33(e, poll);
    EXT_TRUE(mouse.cursor_visible());
    // Mickeys (000Bh), conditional hide (0010h), latch expiry over 2 polls
    mouse.set_position(200, 80);
    e->x86.R_AX = 0x000Bu; mouse.handle_int33(e, poll);
    mouse.set_button(0, true);
    mouse.set_button(0, false);
    e->x86.R_AX = 0x0003u; mouse.handle_int33(e, poll);
    e->x86.R_AX = 0x0003u; mouse.handle_int33(e, poll);
    e->x86.R_AX = 0x0003u; mouse.handle_int33(e, poll);
    EXT_EQ(e->x86.R_BX, 0u);
    e->x86.R_AX = 0x0010u; mouse.handle_int33(e, poll);
    e->x86.R_AX = 0x0099u; mouse.handle_int33(e, poll);
  }

  // VgaMode13Video: all ports, wrap R/W, INT 10h block DAC & attrs, CRTC shake
  {
    X86Machine vm;
    auto& v = vm.video();
    v.vram_write16(0xFFFFu, 0xABCDu);
    EXT_EQ(v.vram_read16(0xFFFFu), 0xABCDu);
    v.vram_write32(0xFFFEu, 0x11223344u);
    EXT_EQ(v.vram_read32(0xFFFEu), 0x11223344u);
    // Attribute / Sequencer / GC / PEL / CRTC / 3BA ports
    (void)v.port_in8(0x03BAu);
    v.port_out8(0x03C0u, 0x05u);
    v.port_out8(0x03C0u, 0x12u);
    EXT_EQ(v.port_in8(0x03C0u), 0x05u);
    EXT_EQ(v.port_in8(0x03C1u), 0x12u);
    v.port_out8(0x03C4u, 0x02u);
    v.port_out8(0x03C5u, 0x0Fu);
    EXT_EQ(v.port_in8(0x03C4u), 0x02u);
    EXT_EQ(v.port_in8(0x03C5u), 0x0Fu);
    v.port_out8(0x03C6u, 0xFEu);
    EXT_EQ(v.port_in8(0x03C6u), 0xFEu);
    v.port_out8(0x03C6u, 0xFFu);
    EXT_EQ(v.port_in8(0x03C7u), 0x03u);
    EXT_EQ(v.port_in8(0x03C8u), 0x00u);
    v.port_out8(0x03CEu, 0x04u);
    v.port_out8(0x03CFu, 0x01u);
    EXT_EQ(v.port_in8(0x03CEu), 0x04u);
    EXT_EQ(v.port_in8(0x03CFu), 0x01u);
    v.port_out8(0x03D4u, 0x0Cu);
    v.port_out8(0x03D5u, 0x01u);
    EXT_EQ(v.port_in8(0x03D4u), 0x0Cu);
    EXT_EQ(v.port_in8(0x03D5u), 0x01u);
    v.latch_frame();  // Non-zero crtc_start_addr_ path!
    v.port_out8(0x03D4u, 0x0Cu);
    v.port_out8(0x03D5u, 0x00u);
    EXT_EQ(v.port_in8(0x03C2u), 0x00u);
    v.port_out8(0x03C2u, 0x00u);

    // INT 10h 00h/03h/1000h/1007h/1012h/1017h/12h/1Ah/default
    std::span<std::uint8_t> ram_sp(vm.guest_ram(), X86Machine::kGuestRamBytes);
    std::uint16_t ax = 0x0003u, bx = 0, cx = 0, dx = 0, es = 0x2000u, bp = 0;
    v.handle_int10(ax, bx, cx, dx, es, bp, 0, ram_sp, 0xF000u, 0xB000u, vm.emu());
    EXT_EQ(v.current_mode(), 0x03u);
    ax = 0x0093u;  // Mode 13h with bit 7 no-clear
    v.handle_int10(ax, bx, cx, dx, es, bp, 0, ram_sp, 0xF000u, 0xB000u, vm.emu());
    ax = 0x0300u; v.handle_int10(ax, bx, cx, dx, es, bp, 0, ram_sp, 0xF000u, 0xB000u);
    ax = 0x1000u; bx = 0x1503u; v.handle_int10(ax, bx, cx, dx, es, bp, 0, ram_sp, 0xF000u, 0xB000u);
    ax = 0x1007u; bx = 0x0003u; v.handle_int10(ax, bx, cx, dx, es, bp, 0, ram_sp, 0xF000u, 0xB000u);
    EXT_EQ(bx >> 8, 0x15u);
    // Block DAC write (1012h) & read (1017h) in conv RAM AND via emu low-mem path
    vm.guest_ram()[0x20000u] = 63u; vm.guest_ram()[0x20001u] = 31u; vm.guest_ram()[0x20002u] = 15u;
    ax = 0x1012u; bx = 5u; cx = 1u; es = 0x2000u; dx = 0u;
    v.handle_int10(ax, bx, cx, dx, es, bp, 0, ram_sp, 0xF000u, 0xB000u, vm.emu());
    ax = 0x1017u; dx = 0x0010u;
    v.handle_int10(ax, bx, cx, dx, es, bp, 0, ram_sp, 0xF000u, 0xB000u, vm.emu());
    EXT_EQ(vm.guest_ram()[0x20010u], 63u);
    // Low-RAM (<0x400) emu-routed read/write
    ax = 0x1017u; es = 0x0000u; dx = 0x0380u; cx = 1u;
    v.handle_int10(ax, bx, cx, dx, es, bp, 0, ram_sp, 0xF000u, 0xB000u, vm.emu());
    ax = 0x1012u;
    v.handle_int10(ax, bx, cx, dx, es, bp, 0, ram_sp, 0xF000u, 0xB000u, vm.emu());
    ax = 0x1200u; bx = 0x0010u;
    v.handle_int10(ax, bx, cx, dx, es, bp, 0, ram_sp, 0xF000u, 0xB000u);
    EXT_EQ(bx, 0x0003u);
    ax = 0x1A00u; v.handle_int10(ax, bx, cx, dx, es, bp, 0, ram_sp, 0xF000u, 0xB000u);
    EXT_EQ(bx, 0x0008u);
    ax = 0x9900u; v.handle_int10(ax, bx, cx, dx, es, bp, 0, ram_sp, 0xF000u, 0xB000u);

    v.mark_glyph_rect(0, 0, 32, 32);
    v.clear_glyph_rect(0, 0, 16, 16);
    v.clear_all_glyphs();
    std::array<std::uint8_t, VgaMode13Video::kTileCount> dirty_m{};
    dirty_m[0] = 1u;
    v.mark_upscale_tiles_dirty(dirty_m);
  }

  // MixedAudio: OPL2 Timer 2 + OPL3, SB Pro Mixer, auto-init/HS/silence/direct
  // DAC/ADC/halt/continue/F2, DMA ports, PC speaker modes 1/2/3 + latch, underflow
  {
    MixedAudio a;
    std::vector<std::uint8_t> dmaram(65536, 0xA0u);
    a.attach_guest_ram(dmaram.data(), dmaram.size());
    int irqs = 0;
    a.set_sb_irq_callback([&]() { ++irqs; });

    // OPL2 Timer 2 + OPL3 register bank 0x222/0x223 -> GenerateBlock3
    a.port_out8(0x0220u, 0x03u);
    a.port_out8(0x0221u, 0xFFu);
    a.port_out8(0x0220u, 0x04u);
    a.port_out8(0x0221u, 0x42u);  // start timer 2
    a.advance_seconds(0.002);
    EXT_TRUE((a.port_in8(0x0220u) & 0xA0u) == 0xA0u);
    a.port_out8(0x0222u, 0x05u);
    a.port_out8(0x0223u, 0x01u);  // Enable OPL3 mode!
    a.advance_seconds(0.005);

    // SB Pro Mixer
    a.port_out8(0x0224u, 0x22u);
    a.port_out8(0x0225u, 0xCCu);
    EXT_EQ(a.port_in8(0x0225u), 0xCCu);

    // DSP reset, direct DAC (0x10) high & low decay, ADC (0x20), speaker off/on
    a.port_out8(0x0226u, 1u);
    a.port_out8(0x0226u, 0u);
    EXT_EQ(a.port_in8(0x022Au), 0xAAu);
    EXT_EQ(a.port_in8(0x022Cu), 0x7Fu);
    a.port_out8(0x022Cu, 0xD1u);
    a.port_out8(0x022Cu, 0x10u);
    a.port_out8(0x022Cu, 0xF0u);
    a.advance_seconds(0.002);
    a.port_out8(0x022Cu, 0x10u);
    a.port_out8(0x022Cu, 0x10u);
    a.advance_seconds(0.002);
    a.port_out8(0x022Cu, 0x20u);
    EXT_EQ(a.port_in8(0x022Au), 0x80u);
    a.port_out8(0x022Cu, 0xD3u);
    a.port_out8(0x022Cu, 0xD8u);
    EXT_EQ(a.port_in8(0x022Au), 0x00u);
    a.port_out8(0x022Cu, 0xD1u);

    // DMA controller ports (0x0D reset, 0x0B autoinit, 0x02/0x03/0x08/0x83 reads)
    a.port_out8(0x000Du, 0u);
    a.port_out8(0x000Bu, 0x59u);  // ch1 auto-init
    a.port_out8(0x0002u, 0x00u); a.port_out8(0x0002u, 0x10u);
    a.port_out8(0x0003u, 0x0Fu); a.port_out8(0x0003u, 0x00u);
    a.port_out8(0x0083u, 0x00u);
    a.port_out8(0x000Au, 0x01u);  // unmask
    a.port_out8(0x000Fu, 0x00u);
    (void)a.port_in8(0x0002u); (void)a.port_in8(0x0002u);
    (void)a.port_in8(0x0003u); (void)a.port_in8(0x0003u);
    EXT_EQ(a.port_in8(0x0083u), 0x00u);
    EXT_EQ(a.port_in8(0x0005u), 0x00u);

    // 0x48 block size + 0x1C auto-init + 0xD0 halt + 0xD4 continue + 0xDA exit
    a.port_out8(0x022Cu, 0x40u); a.port_out8(0x022Cu, 0xA6u);
    a.port_out8(0x022Cu, 0x48u); a.port_out8(0x022Cu, 0x0Fu); a.port_out8(0x022Cu, 0x00u);
    a.port_out8(0x022Cu, 0x1Cu);
    a.port_out8(0x022Cu, 0xD0u);
    a.port_out8(0x022Cu, 0xD4u);
    (void)a.port_in8(0x0003u);
    (void)a.port_in8(0x022Eu);
    a.advance_seconds(0.01);
    EXT_TRUE((a.port_in8(0x0008u) & 0x02u) != 0u);
    a.port_out8(0x022Cu, 0xDAu);
    a.advance_seconds(0.01);

    // 0x90 HS auto-init, 0x91 HS single-cycle, 0x80 silence DAC, 0xF2 immediate IRQ, unknown
    a.port_out8(0x022Cu, 0x90u);
    a.port_out8(0x022Cu, 0xDAu);
    a.advance_seconds(0.005);
    a.port_out8(0x022Cu, 0x91u);
    a.advance_seconds(0.005);
    a.port_out8(0x022Cu, 0x80u); a.port_out8(0x022Cu, 0x04u); a.port_out8(0x022Cu, 0x00u);
    a.advance_seconds(0.005);
    const int before_f2 = irqs;
    a.port_out8(0x022Cu, 0xF2u);
    EXT_EQ(irqs, before_f2 + 1);
    a.port_out8(0x022Cu, 0x33u);  // unknown cmd
    EXT_EQ(a.port_in8(0x022Fu), 0xFFu);

    // PC speaker: PIT ch2 modes 1, 2, 3, latch + port 0x61 on/off ramp
    a.on_pit_control(0x00u);  // ch0 ignored
    a.on_pit_control(0x90u);  // ch2 mode 1 (LSB)
    a.port_out8(0x0042u, 0x80u);
    EXT_EQ(a.port_in8(0x0042u), 0x80u);
    a.on_pit_control(0xA0u);  // ch2 mode 2 (MSB)
    a.port_out8(0x0042u, 0x04u);
    EXT_EQ(a.port_in8(0x0042u), 0x04u);
    a.on_pit_control(0xB6u);  // ch2 mode 3 (LSB/MSB)
    a.port_out8(0x0042u, 0xA9u);
    a.port_out8(0x0042u, 0x04u);
    a.on_pit_control(0x80u);  // latch ch2
    EXT_EQ(a.port_in8(0x0042u), 0xA9u);
    EXT_EQ(a.port_in8(0x0042u), 0x04u);
    a.port_out8(0x0061u, 0x03u);  // speaker on
    (void)a.port_in8(0x0061u);
    a.advance_seconds(0.01);
    a.port_out8(0x0061u, 0x00u);  // speaker off (decay)
    a.advance_seconds(0.01);
    a.advance_seconds(-1.0);
    a.advance_seconds(std::numeric_limits<double>::quiet_NaN());
    EXT_TRUE(a.buffered_frames() > 0u);

    // Pull more frames than buffered -> exercises gentle underflow decay!
    std::vector<std::int16_t> pcm(65536 * 2);
    const std::uint32_t pulled = a.pull_stereo_s16(pcm.data(), 65536);
    EXT_TRUE(pulled > 0u && pulled < 65536u);
  }

  // X86Machine: A20 wraparound & HMA, cross-boundary memio, guest I/O ports
  // (PIT/PIC/KBD/Gameport), INT 13h/15h/1Ah/2Fh/33h, hardware IRQs 0/1/7,
  // dynamic PAL hooks (`kTickSig` + `0x286D0` Big5 trap), speed counters, --skip-intro!
  {
    ExtTempDir td("pal_mach_cov");
    const auto gdir = td.path / "g";
    const auto sdir = td.path / "s";
    std::filesystem::create_directories(gdir);
    std::filesystem::create_directories(sdir);

    // Synthetic COM that exercises:
    //  - INT 13h, INT 15h (88h + 87h), INT 1Ah (00h), INT 2Fh (150Bh + 1510h)
    //  - PIT ch0 modes 1/2/3 + latch + ch2 control via OUT/IN (8-bit & 16-bit)
    //  - PIC IMR/EOI/specific EOI, gameport 0x201, KBD 0x60/0x64
    //  - Cross-boundary writes/reads at 0x00FFE, 0x9FFFE, 0xEFFFE (ROM protect), 0xFFFFE (A20 off & on)
    //  - INT 10h AX=0013h (triggers scan_and_install_pal_hooks!)
    //  - Far call to hooked 0x286D0 Big5 glyph blitter
    //  - Idle loop allowing IRQ 0, IRQ 1 (BIOS trap), and IRQ 7 to fire!
    std::vector<std::uint8_t> com = {
        0xCDu, 0x13u,                    // int 13h
        0xB4u, 0x88u, 0xCDu, 0x15u,      // int 15h AH=88h
        0xB4u, 0x87u, 0xCDu, 0x15u,      // int 15h AH=87h (CF=1)
        0xB4u, 0x00u, 0xCDu, 0x1Au,      // int 1Ah AH=00h
        0xB8u, 0x0Bu, 0x15u, 0xCDu, 0x2Fu,  // int 2Fh 150Bh
        0xB8u, 0x10u, 0x15u, 0xCDu, 0x2Fu,  // int 2Fh 1510h
        0xB8u, 0x99u, 0x99u, 0xCDu, 0x2Fu,  // int 2Fh unknown
        0x31u, 0xC0u, 0xCDu, 0x33u,      // int 33h AX=0000h
        // PIT ch0 mode 1/2/3 + latch + ch2
        0xB0u, 0x14u, 0xE6u, 0x43u,      // out 43h, 14h (ch0 LSB)
        0xB0u, 0x55u, 0xE6u, 0x40u,      // out 40h, 55h
        0xE4u, 0x40u,                    // in al, 40h
        0xB0u, 0x24u, 0xE6u, 0x43u,      // out 43h, 24h (ch0 MSB)
        0xB0u, 0x20u, 0xE6u, 0x40u,      // out 40h, 20h
        0xE4u, 0x40u,                    // in al, 40h
        0xB0u, 0x36u, 0xE6u, 0x43u,      // out 43h, 36h (ch0 LSB/MSB)
        0xB0u, 0x9Cu, 0xE6u, 0x40u,      // divisor = 0x2E9C (~100 Hz)
        0xB0u, 0x2Eu, 0xE6u, 0x40u,
        0xB0u, 0x00u, 0xE6u, 0x43u,      // latch ch0
        0xE4u, 0x40u, 0xE4u, 0x40u,      // read latched LSB/MSB
        0xE4u, 0x40u, 0xE4u, 0x40u,      // read unlatched LSB/MSB
        0xB0u, 0xB6u, 0xE6u, 0x43u,      // ch2 control -> audio
        // PIC, Gameport, KBD, unknown port (plus 16-bit IN/OUT)
        0xE4u, 0x20u, 0xE4u, 0x21u,      // in 20h, 21h
        0xB0u, 0x00u, 0xE6u, 0x21u,      // unmask all IRQs
        0xB0u, 0x60u, 0xE6u, 0x20u,      // specific EOI IRQ0
        0xB0u, 0x20u, 0xE6u, 0x20u,      // non-specific EOI
        0xBAu, 0x01u, 0x02u, 0xECu,      // in al, 201h (gameport)
        0xBAu, 0xFFu, 0x03u, 0xECu,      // in al, 3FFh (unknown)
        0xB0u, 0xEEu, 0xE6u, 0x60u,      // kbd echo
        0xE4u, 0x60u,
        // Cross-boundary 32-bit straddles across 0x01000, 0xA0000, 0xF0000
        0xB8u, 0xFFu, 0x00u, 0x8Eu, 0xC0u,  // mov es, 0x00FF -> 0x00FF0 + 0x0E = 0x00FFE
        0x66u, 0xB8u, 0x11u, 0x22u, 0x33u, 0x44u,
        0x26u, 0x66u, 0xA3u, 0x0Eu, 0x00u,  // mov es:[000Eh], eax
        0x26u, 0x66u, 0xA1u, 0x0Eu, 0x00u,  // mov eax, es:[000Eh]
        0xB8u, 0xFFu, 0x9Fu, 0x8Eu, 0xC0u,  // 0x9FFFE straddle into VRAM
        0x26u, 0x66u, 0xA3u, 0x0Eu, 0x00u,
        0x26u, 0x66u, 0xA1u, 0x0Eu, 0x00u,
        0xB8u, 0xFFu, 0xEFu, 0x8Eu, 0xC0u,  // 0xEFFFE straddle into ROM
        0x26u, 0x66u, 0xA3u, 0x0Eu, 0x00u,
        0x26u, 0x66u, 0xA1u, 0x0Eu, 0x00u,
        0xB8u, 0xFFu, 0xFFu, 0x8Eu, 0xC0u,  // 0xFFFF0 + 0x20 = 0x100010 (A20 off wrap!)
        0x26u, 0xA1u, 0x20u, 0x00u,
        // Trigger Mode 13h & busy-wait loop with STI so IRQs fire
        0xB8u, 0x13u, 0x00u, 0xCDu, 0x10u,
        0xFBu,                           // sti
        0x90u, 0xEBu, 0xFDu,             // loop: nop; jmp loop
    };
    ext_write_bytes(gdir / "M.COM", com);

    MachineConfig cfg;
    cfg.game_dir = gdir;
    cfg.save_dir = sdir;
    cfg.skip_intro = true;
    cfg.speed_multiplier = 4;
    cfg.deterministic = true;
    cfg.cheats.god_mode = true;
    cfg.cheats.xp_mult = 5;
    X86Machine m(cfg);
    EXT_TRUE(m.boot("M.COM"));
    EXT_TRUE(!m.guest_hooked_int09());
    const std::array<std::uint8_t, 4> rom_orig = {
        m.guest_ram()[0xF0000u], m.guest_ram()[0xF0001u],
        m.guest_ram()[0xF0002u], m.guest_ram()[0xF0003u]};

    // Place synthetic PAL INT 08h tick signature AND 0x286D0 Big5 glyph blitter
    // in RAM, and point IVT[0x08] at our synthetic INT 08h handler that sends EOI!
    const std::uint16_t load_seg = m.dos().root_load_seg();
    const std::uint32_t start_lin = static_cast<std::uint32_t>(load_seg) << 4;
    const std::uint16_t isr_seg = static_cast<std::uint16_t>(load_seg + 0x0400u);
    const std::uint32_t isr_lin = static_cast<std::uint32_t>(isr_seg) << 4;
    static constexpr std::uint8_t kSynthInt08[] = {
        0x50u,  // push ax
        0x2Eu, 0xFFu, 0x06u, 0x99u, 0x15u,  // inc word cs:[1599h]
        0x2Eu, 0xA1u, 0x9Bu, 0x15u,         // mov ax, cs:[159Bh]
        0x40u,                              // inc ax
        0x2Eu, 0xA3u, 0x9Bu, 0x15u,         // mov cs:[159Bh], ax
        0xB0u, 0x20u, 0xE6u, 0x20u,         // mov al, 20h; out 20h, al
        0x58u, 0xCFu,                       // pop ax; iret
    };
    std::memcpy(m.guest_ram() + isr_lin, kSynthInt08, sizeof(kSynthInt08));
    ext_write_le16(m.guest_ram() + 0x08u * 4u + 0u, 0x0000u);
    ext_write_le16(m.guest_ram() + 0x08u * 4u + 2u, isr_seg);

    // Place PAL's 0x286D0 prologue (`55 8B EC ... CA 1C 00`), plus synthetic
    // save_screen, restore_screen, and RLE number lcall sites so all 4 hooks
    // (`0xF4`, `0xF5`, `0xF6`, `0xF7`) install and execute end-to-end!
    const std::uint32_t glyph_fn_lin = start_lin + 0x286D0u;
    static constexpr std::uint8_t kSynthGlyphFn[] = {
        0x55u, 0x8Bu, 0xECu,  // push bp; mov bp, sp (will be patched to CD F4 90!)
        0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u,
        0x5Du,                // pop bp
        0xCAu, 0x1Cu, 0x00u,  // retf 0x1C
    };
    std::memcpy(m.guest_ram() + glyph_fn_lin, kSynthGlyphFn, sizeof(kSynthGlyphFn));

    const std::uint32_t save_fn_lin = start_lin + 0x285FDu;
    static constexpr std::uint8_t kSynthSaveFn[] = {
        0x55u, 0x8Bu, 0xECu, 0x1Eu, 0x06u, 0x56u, 0x57u, 0xFCu,
        0xB8u, 0x00u, 0xA0u, 0x8Eu, 0xD8u, 0x33u, 0xF6u, 0xC4u,
        0x7Eu, 0x06u, 0xB9u, 0x80u, 0x3Eu, 0xF3u, 0x66u, 0xA5u,
        0x5Fu, 0x5Eu, 0x07u, 0x1Fu, 0x5Du, 0xCAu, 0x04u, 0x00u,
    };
    std::memcpy(m.guest_ram() + save_fn_lin, kSynthSaveFn, sizeof(kSynthSaveFn));

    const std::uint32_t restore_fn_lin = start_lin + 0x2861Du;
    static constexpr std::uint8_t kSynthRestoreFn[] = {
        0x55u, 0x8Bu, 0xECu, 0x1Eu, 0x06u, 0x56u, 0x57u, 0xFCu,
        0xB8u, 0x00u, 0xA0u, 0x8Eu, 0xC0u, 0x33u, 0xFFu, 0xC5u,
        0x76u, 0x06u, 0x8Cu, 0xDAu, 0x8Bu, 0xC6u, 0xC1u, 0xE8u,
        0x04u, 0x5Fu, 0x5Eu, 0x07u, 0x1Fu, 0x5Du, 0xCAu, 0x04u, 0x00u,
    };
    std::memcpy(m.guest_ram() + restore_fn_lin, kSynthRestoreFn,
                sizeof(kSynthRestoreFn));

    const std::uint32_t rle_site_lin = start_lin + 0x28740u;
    const std::uint32_t rle_stub_lin = start_lin + 0x28780u;
    const std::uint16_t rle_stub_seg = static_cast<std::uint16_t>(rle_stub_lin >> 4);
    const std::uint16_t rle_stub_off = static_cast<std::uint16_t>(rle_stub_lin & 0x0Fu);
    const std::uint8_t kSynthRleSite[] = {
        0xD1u, 0xE0u, 0x8Bu, 0xD8u, 0x03u, 0x5Cu, 0x0Au, 0x8Eu, 0x44u, 0x02u,
        0x06u, 0x53u, 0xBBu, 0xFEu, 0x0Du, 0x1Eu, 0x07u, 0x06u, 0x53u,
        0x9Au,
        static_cast<std::uint8_t>(rle_stub_off & 0xFFu),
        static_cast<std::uint8_t>(rle_stub_off >> 8),
        static_cast<std::uint8_t>(rle_stub_seg & 0xFFu),
        static_cast<std::uint8_t>(rle_stub_seg >> 8),
        0x83u, 0x6Eu, 0xE6u, 0x06u,
        0xCBu,  // retf back to caller
    };
    std::memcpy(m.guest_ram() + rle_site_lin, kSynthRleSite, sizeof(kSynthRleSite));
    static constexpr std::uint8_t kSynthRleStub[] = {0xCAu, 0x10u, 0x00u};  // retf 0x10
    std::memcpy(m.guest_ram() + rle_stub_lin, kSynthRleStub, sizeof(kSynthRleStub));

    // Place synthetic `PAL_AwardBattleExp(int16_t* pExpGained)` matching the
    // exact QuickBASIC entry signature so trap 0xF8 installs and runs!
    const std::uint32_t exp_fn_lin = start_lin + 0x28800u;
    const std::uint16_t qb_stub_seg = static_cast<std::uint16_t>((start_lin + 0x27000u) >> 4);
    m.guest_ram()[(static_cast<std::uint32_t>(qb_stub_seg) << 4) + 0x1C97u] = 0xCBu;  // retf
    const std::uint8_t kSynthBattleExpFn[] = {
        0xB9u, 0x38u, 0x00u,                    // mov cx, 0x0038 -> patched to CD F8 90
        0xBBu, 0x01u, 0x00u,                    // mov bx, 0x0001
        0x9Au, 0x97u, 0x1Cu,
        static_cast<std::uint8_t>(qb_stub_seg & 0xFFu),
        static_cast<std::uint8_t>(qb_stub_seg >> 8),
        0xC7u, 0x46u, 0xECu, 0x4Cu, 0x00u,      // mov word [bp-14h], 0x4C
        0xC7u, 0x46u, 0xEAu, 0x3Cu, 0x00u,      // mov word [bp-16h], 0x3C
        0xC7u, 0x46u, 0xE8u, 0x08u, 0x00u,      // mov word [bp-18h], 0x08
        0xC7u, 0x46u, 0xE6u, 0xFFu, 0xFFu,      // mov word [bp-1Ah], 0xFFFF
        0xCAu, 0x02u, 0x00u,                    // retf 2
    };
    std::memcpy(m.guest_ram() + exp_fn_lin, kSynthBattleExpFn, sizeof(kSynthBattleExpFn));

    // Inject modifier-only key first to verify INT 09h modifier filter does NOT enqueue a key,
    // then shifted 'a' -> 'A', plus a 1-byte SB DMA probe so IRQ0, IRQ1, IRQ7 all fire!
    m.inject_key_scancode(0x2Au, true);   // Left Shift (make)
    m.run_frame(1.0 / 60.0, 0.002);
    // Modifier-only scancode must not queue a phantom BIOS key
    EXT_TRUE(!m.dos().has_keys());
    m.inject_key_scancode(0x1Eu, true);   // 'a' -> 'A' via BIOS INT 09h trap
    m.inject_key_scancode(0x1Eu, false);  // break code ignored by BIOS trap
    m.release_all_keys();
    // Program a 1-byte SB DMA probe so sb_dma_short_probe() triggers IRQ 7
    m.audio().port_out8(0x022Cu, 0x40u);
    m.audio().port_out8(0x022Cu, 0xA6u);
    m.audio().port_out8(0x022Cu, 0x14u);
    m.audio().port_out8(0x022Cu, 0x00u);
    m.audio().port_out8(0x022Cu, 0x00u);

    // Run frames -> hooks discovered, IRQs 0/1/7 fire, speed counters advance, --skip-intro runs!
    for (int f = 0; f < 30; ++f) {
      m.run_frame(1.0 / 60.0, 0.002);
    }
    EXT_TRUE(m.pal_hooks_installed());
    EXT_TRUE(m.irq0_count() >= 1u);
    EXT_TRUE(m.irq1_count() >= 1u);
    EXT_TRUE(m.irq7_count() >= 1u);
    EXT_EQ(m.guest_ram()[glyph_fn_lin + 0], 0xCDu);
    EXT_EQ(m.guest_ram()[glyph_fn_lin + 1], 0xF4u);
    EXT_EQ(m.guest_ram()[save_fn_lin + 0], 0xCDu);
    EXT_EQ(m.guest_ram()[save_fn_lin + 1], 0xF5u);
    EXT_EQ(m.guest_ram()[restore_fn_lin + 0], 0xCDu);
    EXT_EQ(m.guest_ram()[restore_fn_lin + 1], 0xF6u);
    EXT_EQ(m.guest_ram()[rle_site_lin + 19u + 0u], 0xCDu);
    EXT_EQ(m.guest_ram()[rle_site_lin + 19u + 1u], 0xF7u);
    EXT_TRUE(m.pal_battle_exp_hooked());
    EXT_TRUE(m.cheats().battle_exp_hooked());
    EXT_EQ(m.guest_ram()[exp_fn_lin + 0u], 0xCDu);
    EXT_EQ(m.guest_ram()[exp_fn_lin + 1u], 0xF8u);
    EXT_EQ(m.guest_ram()[exp_fn_lin + 2u], 0x90u);
    EXT_EQ(std::string(font_scale_mode_name(FontScaleMode::Unscaled)), "unscaled");
    EXT_EQ(std::string(font_scale_mode_name(FontScaleMode::Scaled)), "scaled");
    EXT_EQ(std::string(font_scale_mode_name(FontScaleMode::Hd4x)), "hd4x");
    EXT_TRUE(ext_read_le16(m.guest_ram() + isr_lin + 0x1599u) > 0u);
    // ROM at 0xF0000 must remain write-protected after M.COM's 0xEFFFE straddle write
    EXT_EQ(m.guest_ram()[0xF0000u], rom_orig[0]);
    EXT_EQ(m.guest_ram()[0xF0001u], rom_orig[1]);
    EXT_EQ(m.guest_ram()[0xF0002u], rom_orig[2]);
    EXT_EQ(m.guest_ram()[0xF0003u], rom_orig[3]);

    // Enable A20 and read/write HMA (0x100000..0x10FFFF) via synthetic x86,
    // AND far-call the hooked 0x286D0 glyph blitter with 7 far-pointer args!
    m.emu()->x86.R_AH = 0x03u;
    m.xms().handle_xms_call(m.emu());
    EXT_TRUE(m.xms().a20_enabled());

    // Populate arguments in segment 0x4000:
    //  +0x00: x = 16, +0x02: y = 16, +0x04: 30B bitmap, +0x30: style = 1,
    //  +0x32: fg = 0x5F, +0x34: bg = 0, +0x36: dst_seg = 0xA000
    const std::uint32_t arg_base = 0x40000u;
    ext_write_le16(m.guest_ram() + arg_base + 0x00u, 16u);
    ext_write_le16(m.guest_ram() + arg_base + 0x02u, 16u);
    std::memset(m.guest_ram() + arg_base + 0x04u, 0xFF, 30);
    ext_write_le16(m.guest_ram() + arg_base + 0x30u, 1u);
    ext_write_le16(m.guest_ram() + arg_base + 0x32u, 0x5Fu);
    ext_write_le16(m.guest_ram() + arg_base + 0x34u, 0u);
    ext_write_le16(m.guest_ram() + arg_base + 0x36u, 0xA000u);

    const std::uint16_t fn_seg = static_cast<std::uint16_t>(glyph_fn_lin >> 4);
    const std::uint16_t fn_off = static_cast<std::uint16_t>(glyph_fn_lin & 0x0Fu);
    std::vector<std::uint8_t> call_glyph;
    auto push_far = [&](std::uint16_t seg, std::uint16_t off) {
      call_glyph.push_back(0x68u);
      call_glyph.push_back(static_cast<std::uint8_t>(seg & 0xFFu));
      call_glyph.push_back(static_cast<std::uint8_t>(seg >> 8));
      call_glyph.push_back(0x68u);
      call_glyph.push_back(static_cast<std::uint8_t>(off & 0xFFu));
      call_glyph.push_back(static_cast<std::uint8_t>(off >> 8));
    };
    // HMA write/read with A20 enabled (0xFFFF:0x0020 -> 0x100010)
    call_glyph.insert(call_glyph.end(), {
        0xB8u, 0xFFu, 0xFFu, 0x8Eu, 0xC0u,  // mov es, 0xFFFF
        0xB8u, 0x34u, 0x12u,
        0x26u, 0xA3u, 0x20u, 0x00u,         // mov es:[0020h], ax
        0x26u, 0xA1u, 0x20u, 0x00u,         // mov ax, es:[0020h]
    });
    // Push 7 far pointers (x, y, glyph, style, fg, bg, dst_seg) + call far
    push_far(0x4000u, 0x0000u);  // x
    push_far(0x4000u, 0x0002u);  // y
    push_far(0x4000u, 0x0004u);  // glyph
    push_far(0x4000u, 0x0030u);  // style
    push_far(0x4000u, 0x0032u);  // fg
    push_far(0x4000u, 0x0034u);  // bg
    push_far(0x4000u, 0x0036u);  // dst_seg
    call_glyph.push_back(0x9Au);
    call_glyph.push_back(static_cast<std::uint8_t>(fn_off & 0xFFu));
    call_glyph.push_back(static_cast<std::uint8_t>(fn_off >> 8));
    call_glyph.push_back(static_cast<std::uint8_t>(fn_seg & 0xFFu));
    call_glyph.push_back(static_cast<std::uint8_t>(fn_seg >> 8));
    // Also test out-of-bounds x (at +0x38, without clobbering Call #1's x=16 at +0x00)
    // and near-ptr fallback (seg=0) -> cleanly ignored without erasing Call #1's glyph!
    ext_write_le16(m.guest_ram() + arg_base + 0x38u, 500u);
    push_far(0x4000u, 0x0038u);
    push_far(0x0000u, 0x0002u);
    push_far(0x4000u, 0x0004u);
    push_far(0x4000u, 0x0030u);
    push_far(0x4000u, 0x0032u);
    push_far(0x4000u, 0x0034u);
    push_far(0x4000u, 0x0036u);
    call_glyph.push_back(0x9Au);
    call_glyph.push_back(static_cast<std::uint8_t>(fn_off & 0xFFu));
    call_glyph.push_back(static_cast<std::uint8_t>(fn_off >> 8));
    call_glyph.push_back(static_cast<std::uint8_t>(fn_seg & 0xFFu));
    call_glyph.push_back(static_cast<std::uint8_t>(fn_seg >> 8));

    // Exercise Style 2 Big5 trap (with pre-write surface), save_screen (0xF5),
    // restore_screen (0xF6), and RLE number trap (0xF7) in the same run!
    ext_write_le16(m.guest_ram() + arg_base + 0x3Au, 2u);   // style=2
    ext_write_le16(m.guest_ram() + arg_base + 0x3Cu, 48u);  // x=48
    ext_write_le16(m.guest_ram() + arg_base + 0x3Eu, 48u);  // y=48
    ext_write_le16(m.guest_ram() + arg_base + 0x60u, 80u);  // rle x=80
    ext_write_le16(m.guest_ram() + arg_base + 0x62u, 80u);  // rle y=80
    static constexpr std::uint8_t kRleDigit[] = {
        2u, 0u, 2u, 0u,  // w=2, h=2
        2u, 0x00u, 0x1Eu,
        0x82u,
    };
    std::memcpy(m.guest_ram() + arg_base + 0x40u, kRleDigit, sizeof(kRleDigit));
    for (int r = 0; r < 15; ++r) {
      for (int c = 0; c < 15; ++c) {
        // 0x40 -> dimmed low nibble (0 >> 1) == 0 -> exact match 0x40!
        m.video().vram_write8(static_cast<std::uint32_t>((48 + r) * 320 + (48 + c)), 0x40u);
      }
    }
    m.video().vram_write8(80u * 320u + 80u, 0x00u);
    m.video().vram_write8(80u * 320u + 81u, 0x1Eu);

    const std::uint16_t save_seg = static_cast<std::uint16_t>(save_fn_lin >> 4);
    const std::uint16_t save_off = static_cast<std::uint16_t>(save_fn_lin & 0x0Fu);
    const std::uint16_t rest_seg = static_cast<std::uint16_t>(restore_fn_lin >> 4);
    const std::uint16_t rest_off = static_cast<std::uint16_t>(restore_fn_lin & 0x0Fu);
    const std::uint32_t rle_call_lin = rle_site_lin + 19u;
    const std::uint16_t rle_cseg = static_cast<std::uint16_t>(rle_call_lin >> 4);
    const std::uint16_t rle_coff = static_cast<std::uint16_t>(rle_call_lin & 0x0Fu);

    auto emit_lcall = [&](std::uint16_t seg, std::uint16_t off) {
      call_glyph.push_back(0x9Au);
      call_glyph.push_back(static_cast<std::uint8_t>(off & 0xFFu));
      call_glyph.push_back(static_cast<std::uint8_t>(off >> 8));
      call_glyph.push_back(static_cast<std::uint8_t>(seg & 0xFFu));
      call_glyph.push_back(static_cast<std::uint8_t>(seg >> 8));
    };
    // Style 2 Big5 call targeting 0xA000 at (48, 48)
    push_far(0x4000u, 0x003Cu);  // x=48
    push_far(0x4000u, 0x003Eu);  // y=48
    push_far(0x4000u, 0x0004u);  // glyph
    push_far(0x4000u, 0x003Au);  // style=2
    push_far(0x4000u, 0x0032u);  // fg
    push_far(0x4000u, 0x0034u);  // bg
    push_far(0x4000u, 0x0036u);  // dst_seg=0xA000
    emit_lcall(fn_seg, fn_off);
    // save_screen(0x6000:0000) -> saves front glyphs to 0x6000
    push_far(0x6000u, 0x0000u);
    emit_lcall(save_seg, save_off);
    // restore_screen(0x6000:0000) -> restores glyphs from 0x6000
    push_far(0x6000u, 0x0000u);
    emit_lcall(rest_seg, rest_off);
    // Jump directly to patched RLE number trap with args at [sp+0..15]
    call_glyph.insert(call_glyph.end(), {0x89u, 0xE5u});  // mov bp, sp
    const std::uint16_t ret_off =
        static_cast<std::uint16_t>(0x0100u + call_glyph.size() + 35u);
    push_far(0x4000u, ret_off);  // return addr for kSynthRleSite's trailing `retf`
    push_far(0x4000u, 0x0060u);  // x=80
    push_far(0x4000u, 0x0062u);  // y=80
    push_far(0x4000u, 0x0040u);  // rle_ptr
    push_far(0x4000u, 0x0036u);  // dst_seg_ptr -> 0xA000
    call_glyph.push_back(0xEAu);  // jmp far rle_cseg:rle_coff
    call_glyph.push_back(static_cast<std::uint8_t>(rle_coff & 0xFFu));
    call_glyph.push_back(static_cast<std::uint8_t>(rle_coff >> 8));
    call_glyph.push_back(static_cast<std::uint8_t>(rle_cseg & 0xFFu));
    call_glyph.push_back(static_cast<std::uint8_t>(rle_cseg >> 8));
    EXT_EQ(static_cast<std::uint16_t>(0x0100u + call_glyph.size()), ret_off);
    call_glyph.insert(call_glyph.end(), {0xB8u, 0x00u, 0x4Cu, 0xCDu, 0x21u});

    // Exercise hooked `PAL_AwardBattleExp` (`0xF8`) BEFORE `call_glyph` exits via INT 21h 4Ch:
    //  1. Normal case (raw=100, x5 -> *pExpGained == 500, CX == 0x0038)
    //  2. Zero case (raw=0 -> stays 0)
    //  3. Overflow case (raw=1000, x50 -> *pExpGained == 32767, living hero 0
    //     primary + secondary dwExp pre-boosted by 17233, dead hero 1 untouched!)
    {
      const std::uint16_t exp_fn_seg = static_cast<std::uint16_t>(exp_fn_lin >> 4);
      const std::uint16_t exp_fn_off = static_cast<std::uint16_t>(exp_fn_lin & 0x0Fu);
      const std::uint16_t dgroup_seg = 0x5000u;
      const std::uint32_t dgroup_lin = static_cast<std::uint32_t>(dgroup_seg) << 4;
      const std::uint16_t arrays_seg = 0x5400u;
      const std::uint32_t arrays_lin = static_cast<std::uint32_t>(arrays_seg) << 4;
      // Party array at arrays_seg:0x0000 (stride 10): slot 0 = hero 0, slot 1 = hero 1
      ext_write_le16(m.guest_ram() + dgroup_lin + 0x0E2Cu, 1u);  // wMaxPartyMemberIndex = 1
      ext_write_le16(m.guest_ram() + dgroup_lin + 0x049Cu + 0x02u, arrays_seg);
      ext_write_le16(m.guest_ram() + dgroup_lin + 0x049Cu + 0x0Au, 0x0000u);
      ext_write_le16(m.guest_ram() + arrays_lin + 0u, 0u);   // hero 0
      ext_write_le16(m.guest_ram() + arrays_lin + 10u, 1u);  // hero 1
      // PlayerRoles at arrays_seg:0x0100 (stride 6): HP at field 9 (+0x6C)
      ext_write_le16(m.guest_ram() + dgroup_lin + 0x0976u + 0x02u, arrays_seg);
      ext_write_le16(m.guest_ram() + dgroup_lin + 0x0976u + 0x0Au, 0x0100u);
      ext_write_le16(m.guest_ram() + dgroup_lin + 0x0976u + 0x12u, 6u);
      ext_write_le16(m.guest_ram() + arrays_lin + 0x0100u + 0x6Cu + 0u, 100u);  // hero 0 alive
      ext_write_le16(m.guest_ram() + arrays_lin + 0x0100u + 0x6Cu + 2u, 0u);    // hero 1 dead
      // AllExperience at arrays_seg:0x0600 (8 stats x 6 heroes x 8 bytes, stride 6)
      ext_write_le16(m.guest_ram() + dgroup_lin + 0x0862u + 0x02u, arrays_seg);
      ext_write_le16(m.guest_ram() + dgroup_lin + 0x0862u + 0x0Au, 0x0600u);
      ext_write_le16(m.guest_ram() + dgroup_lin + 0x0862u + 0x12u, 6u);
      const std::uint32_t exp_arr = arrays_lin + 0x0600u;
      ext_write_le32(m.guest_ram() + exp_arr + (0u * 6u + 0u) * 8u, 1000u);  // hero 0 primary
      ext_write_le32(m.guest_ram() + exp_arr + (0u * 6u + 1u) * 8u, 500u);   // hero 1 primary
      ext_write_le16(m.guest_ram() + exp_arr + (1u * 6u + 0u) * 8u + 6u, 3u);  // hero 0 stat1 wCount=3
      ext_write_le16(m.guest_ram() + exp_arr + (3u * 6u + 0u) * 8u + 6u, 1u);  // hero 0 stat3 wCount=1

      auto run_battle_exp = [&](std::uint16_t raw_val) {
        ext_write_le16(m.guest_ram() + dgroup_lin + 0x0E42u, raw_val);
        std::vector<std::uint8_t> call_exp = {
            0xB8u,
            static_cast<std::uint8_t>(dgroup_seg & 0xFFu),
            static_cast<std::uint8_t>(dgroup_seg >> 8),
            0x8Eu, 0xD8u,              // mov ds, dgroup_seg
            0xBDu, 0x00u, 0x0Fu,       // mov bp, 0x0F00 (scratch frame for tail writes)
            0x31u, 0xC9u,              // xor cx, cx (trap must set CX = 0x0038)
            0x68u, 0x42u, 0x0Eu,       // push 0x0E42 (&wBattleExp)
            0x9Au,
            static_cast<std::uint8_t>(exp_fn_off & 0xFFu),
            static_cast<std::uint8_t>(exp_fn_off >> 8),
            static_cast<std::uint8_t>(exp_fn_seg & 0xFFu),
            static_cast<std::uint8_t>(exp_fn_seg >> 8),
            0x89u, 0x0Eu, 0x50u, 0x0Eu,  // mov [0x0E50], cx (verify CX == 0x0038)
            0xEBu, 0xFEu,                // jmp $
        };
        m.load_synthetic_code(0x4000u, 0x0300u, call_exp, 0x4000u, 0x0FFEu);
        m.step_instructions(100);
      };

      run_battle_exp(100u);
      EXT_EQ(ext_read_le16(m.guest_ram() + dgroup_lin + 0x0E42u), 500u);
      EXT_EQ(ext_read_le16(m.guest_ram() + dgroup_lin + 0x0E50u), 0x0038u);

      run_battle_exp(0u);
      EXT_EQ(ext_read_le16(m.guest_ram() + dgroup_lin + 0x0E42u), 0u);

      CheatConfig ovf_cfg = m.cheats().config();
      ovf_cfg.xp_mult = 50;
      m.cheats().set_config(ovf_cfg);
      run_battle_exp(1000u);
      EXT_EQ(ext_read_le16(m.guest_ram() + dgroup_lin + 0x0E42u), 32767u);
      EXT_EQ(ext_read_le32(m.guest_ram() + exp_arr + (0u * 6u + 0u) * 8u), 1000u + 17233u);
      EXT_EQ(ext_read_le32(m.guest_ram() + exp_arr + (1u * 6u + 0u) * 8u), (17233u * 2u * 3u) / 4u);
      EXT_EQ(ext_read_le32(m.guest_ram() + exp_arr + (3u * 6u + 0u) * 8u), (17233u * 2u * 1u) / 4u);
      EXT_EQ(ext_read_le32(m.guest_ram() + exp_arr + (0u * 6u + 1u) * 8u), 500u);
    }

    // Paint matching 0x5F VRAM under (16,16) so hooked 0x286D0 glyph reconciles live
    for (int r = 0; r < 15; ++r) {
      const std::uint8_t row_fg =
          (r >= 6) ? static_cast<std::uint8_t>(0x5Fu - (r - 5)) : 0x5Fu;
      for (int c = 0; c < 15; ++c) {
        m.video().vram_write8(static_cast<std::uint32_t>((16 + r) * 320 + (16 + c)), row_fg);
      }
    }
    m.load_synthetic_code(0x4000u, 0x0100u, call_glyph, 0x4000u, 0x0FFEu);
    m.step_instructions(30000);
    EXT_EQ(ext_read_le16(m.guest_ram() + 0x100010u), 0x1234u);
    m.video().latch_frame();
    m.glyph_layer().sync_and_latch(m.video());
    EXT_TRUE(m.glyph_layer().has_active_glyphs());
    EXT_TRUE(!m.glyph_layer().has_hd_overlay());
    EXT_TRUE(m.video().latched_has_glyph_mask());
    EXT_EQ(m.video().latched_glyph_mask()[48u * 320u + 48u], 1u);
    EXT_EQ(m.video().latched_glyph_mask()[80u * 320u + 80u], 1u);
    EXT_EQ(m.video().latched_glyph_mask()[80u * 320u + 81u], 1u);

    // Direct real-mode hardware IRQ vectoring must NOT drop software INT 21h calls,
    // AND early --skip-intro termination must release Space (0x39)!
    {
      // Loop calling INT 21h AH=30h (get DOS version -> AL=5); if AL!=5 exit 0xEE,
      // wait until BDA [0x046C] advances by >= 2 ticks, then exit 0x00!
      const std::vector<std::uint8_t> prog = {
          0xFBu,                       // 0: sti
          0xB4u, 0x00u, 0xCDu, 0x1Au,  // 1..4: int 1Ah -> dx
          0x89u, 0xD3u,                // 5..6: mov bx, dx
          // 7: loop
          0xB4u, 0x30u, 0xCDu, 0x21u,  // 7..10: int 21h AH=30h (AL=5)
          0x3Cu, 0x05u,                // 11..12: cmp al, 5
          0x75u, 0x10u,                // 13..14: jne fail (+16 -> 15+16 = 31)
          0xB4u, 0x00u, 0xCDu, 0x1Au,  // 15..18: int 1Ah
          0x29u, 0xDAu,                // 19..20: sub dx, bx
          0x83u, 0xFAu, 0x02u,         // 21..23: cmp dx, 2
          0x72u, 0xEDu,                // 24..25: jb loop (-19 -> 26-19 = 7)
          0xB8u, 0x00u, 0x4Cu,         // 26..28: mov ax, 4C00h
          0xCDu, 0x21u,                // 29..30: int 21h
          // 31: fail
          0xB8u, 0xEEu, 0x4Cu,         // 31..33: mov ax, 4CEEh
          0xCDu, 0x21u,                // 34..35: int 21h
      };
      ext_write_bytes(gdir / "IRQSW.COM", prog);
      MachineConfig icfg;
      icfg.game_dir = gdir;
      icfg.save_dir = sdir;
      icfg.deterministic = true;
      X86Machine im(icfg);
      EXT_TRUE(im.boot("IRQSW.COM"));
      for (int f = 0; f < 40 && !im.exited(); ++f) {
        im.run_frame(1.0 / 60.0, 0.005);
      }
      EXT_TRUE(im.exited());
      EXT_EQ(im.exit_code(), 0u);
      EXT_TRUE(im.irq0_count() >= 2u);
    }

    // Early --skip-intro termination while Space is held (countdown==430) must release Space!
    {
      MachineConfig scfg;
      scfg.game_dir = gdir;
      scfg.save_dir = sdir;
      scfg.skip_intro = true;
      scfg.deterministic = true;
      X86Machine sm(scfg);
      EXT_TRUE(sm.boot("M.COM"));
      const std::uint16_t ls = sm.dos().root_load_seg();
      const std::uint16_t iseg = static_cast<std::uint16_t>(ls + 0x0400u);
      const std::uint32_t ilin = static_cast<std::uint32_t>(iseg) << 4;
      std::memcpy(sm.guest_ram() + ilin, kSynthInt08, sizeof(kSynthInt08));
      ext_write_le16(sm.guest_ram() + 0x08u * 4u + 0u, 0x0000u);
      ext_write_le16(sm.guest_ram() + 0x08u * 4u + 2u, iseg);
      // Run frames until --skip-intro holds Space (0x39)
      bool saw_space_held = false;
      for (int f = 0; f < 30; ++f) {
        sm.run_frame(1.0 / 60.0, 0.002);
        if (sm.keyboard().is_scancode_down(0x39u)) {
          saw_space_held = true;
          break;
        }
      }
      EXT_TRUE(saw_space_held);
      // Activate a glyph tile so next frame triggers early --skip-intro exit -> Space MUST release!
      std::array<std::uint8_t, 30> solid{};
      solid.fill(0xFFu);
      for (int r = 0; r < 15; ++r) {
        for (int c = 0; c < 15; ++c) {
          sm.video().vram_write8(static_cast<std::uint32_t>((16 + r) * 320 + (16 + c)), 0x0Fu);
        }
      }
      sm.glyph_layer().on_big5_glyph_15x15(16, 16, solid, 0x0Fu, false, 0u, 0xA000u, sm.video());
      sm.video().latch_frame();
      sm.glyph_layer().sync_and_latch(sm.video());
      EXT_TRUE(sm.glyph_layer().active_tile_count() > 0);
      sm.run_frame(1.0 / 60.0, 0.002);
      EXT_TRUE(!sm.keyboard().is_scancode_down(0x39u));
      EXT_EQ(sm.effective_speed_multiplier(), 1);
    }
  }
}

// ============================================================================
// 4. VFS, EmbeddedVfs, Manifest, Cheats, Upscaler, Mailboxes, GlRenderer, CLI
// ============================================================================
struct ExtMockGlState {
  int max_tex = 4096;
  int compile_ok = 1;
  int link_ok = 1;
  int fail_create_shader = 0;
  int fail_create_prog = 0;
  int fail_gen_tex = 0;
  pal::gpu::GLenum gl_err = 0;
  pal::gpu::GLenum fail_tex_err = 0;
  pal::gpu::GLenum fail_tex_sub_err = 0;
  pal::gpu::GLenum fbo_status = pal::gpu::kGlFramebufferComplete;
  pal::gpu::GLuint next_id = 1;
  int draw_calls = 0;
  int scissor_calls = 0;
  int tex_image_calls = 0;
  int tex_sub_calls = 0;
  pal::gpu::GLenum active_tex_unit = pal::gpu::kGlTexture0;
  std::array<pal::gpu::GLuint, 8> bound_tex{};
  std::unordered_map<pal::gpu::GLuint, pal::gpu::GLint> tex_internal_fmt;
  pal::gpu::GLint last_overlay_active = -1;
  pal::gpu::GLuint last_draw_tex0 = 0;
  pal::gpu::GLuint last_draw_tex1 = 0;
  pal::gpu::GLenum last_draw_active_unit = 0;
  pal::gpu::GLint last_draw_overlay_active = -1;
  std::unordered_set<pal::gpu::GLuint> live_objects;
};
ExtMockGlState* g_emg = nullptr;

const pal::gpu::GLubyte* PAL_GL_APIENTRY emg_get_string(pal::gpu::GLenum) {
  return reinterpret_cast<const pal::gpu::GLubyte*>("3.3.0 ExtMockGL");
}
void PAL_GL_APIENTRY emg_get_iv(pal::gpu::GLenum p, pal::gpu::GLint* d) {
  *d = (p == pal::gpu::kGlMaxTextureSize && g_emg) ? g_emg->max_tex : 3;
}
pal::gpu::GLenum PAL_GL_APIENTRY emg_get_error() {
  if (!g_emg) return 0;
  const auto e = g_emg->gl_err;
  g_emg->gl_err = 0;
  return e;
}
void PAL_GL_APIENTRY emg_noop_e(pal::gpu::GLenum) {}
void PAL_GL_APIENTRY emg_active_tex(pal::gpu::GLenum unit) {
  if (g_emg) g_emg->active_tex_unit = unit;
}
void PAL_GL_APIENTRY emg_vp(pal::gpu::GLint, pal::gpu::GLint, pal::gpu::GLsizei, pal::gpu::GLsizei) {}
void PAL_GL_APIENTRY emg_scissor(pal::gpu::GLint, pal::gpu::GLint, pal::gpu::GLsizei, pal::gpu::GLsizei) {
  if (g_emg) ++g_emg->scissor_calls;
}
void PAL_GL_APIENTRY emg_cc(pal::gpu::GLfloat, pal::gpu::GLfloat, pal::gpu::GLfloat, pal::gpu::GLfloat) {}
void PAL_GL_APIENTRY emg_clr(pal::gpu::GLbitfield) {}
void PAL_GL_APIENTRY emg_ps(pal::gpu::GLenum, pal::gpu::GLint) {}
void PAL_GL_APIENTRY emg_gen(pal::gpu::GLsizei n, pal::gpu::GLuint* ids) {
  for (pal::gpu::GLsizei i = 0; i < n; ++i) {
    const pal::gpu::GLuint id = g_emg ? g_emg->next_id++ : 1u;
    ids[i] = id;
    if (g_emg) g_emg->live_objects.insert(id);
  }
}
void PAL_GL_APIENTRY emg_gen_tex(pal::gpu::GLsizei n, pal::gpu::GLuint* ids) {
  for (pal::gpu::GLsizei i = 0; i < n; ++i) {
    if (g_emg && g_emg->fail_gen_tex != 0) {
      ids[i] = 0u;
      continue;
    }
    const pal::gpu::GLuint id = g_emg ? g_emg->next_id++ : 1u;
    ids[i] = id;
    if (g_emg) g_emg->live_objects.insert(id);
  }
}
void PAL_GL_APIENTRY emg_del(pal::gpu::GLsizei n, const pal::gpu::GLuint* ids) {
  if (!g_emg || !ids) return;
  for (pal::gpu::GLsizei i = 0; i < n; ++i) {
    if (ids[i] != 0u) {
      g_emg->live_objects.erase(ids[i]);
      g_emg->tex_internal_fmt.erase(ids[i]);
    }
  }
}
void PAL_GL_APIENTRY emg_b2(pal::gpu::GLenum, pal::gpu::GLuint) {}
void PAL_GL_APIENTRY emg_bind_tex(pal::gpu::GLenum target, pal::gpu::GLuint id) {
  if (!g_emg || target != pal::gpu::kGlTexture2D) return;
  const std::size_t idx =
      (g_emg->active_tex_unit >= pal::gpu::kGlTexture0)
          ? static_cast<std::size_t>(g_emg->active_tex_unit - pal::gpu::kGlTexture0)
          : 0u;
  if (idx < g_emg->bound_tex.size()) {
    g_emg->bound_tex[idx] = id;
  }
}
void PAL_GL_APIENTRY emg_tp(pal::gpu::GLenum, pal::gpu::GLenum, pal::gpu::GLint) {}
void PAL_GL_APIENTRY emg_ti(pal::gpu::GLenum, pal::gpu::GLint, pal::gpu::GLint internal_fmt,
                            pal::gpu::GLsizei, pal::gpu::GLsizei, pal::gpu::GLint,
                            pal::gpu::GLenum, pal::gpu::GLenum, const void*) {
  if (g_emg) {
    ++g_emg->tex_image_calls;
    const std::size_t idx =
        (g_emg->active_tex_unit >= pal::gpu::kGlTexture0)
            ? static_cast<std::size_t>(g_emg->active_tex_unit - pal::gpu::kGlTexture0)
            : 0u;
    if (idx < g_emg->bound_tex.size() && g_emg->bound_tex[idx] != 0u) {
      g_emg->tex_internal_fmt[g_emg->bound_tex[idx]] = internal_fmt;
    }
    if (g_emg->fail_tex_err != 0u) {
      g_emg->gl_err = g_emg->fail_tex_err;
    }
  }
}
void PAL_GL_APIENTRY emg_ts(pal::gpu::GLenum, pal::gpu::GLint, pal::gpu::GLint,
                            pal::gpu::GLint, pal::gpu::GLsizei, pal::gpu::GLsizei,
                            pal::gpu::GLenum, pal::gpu::GLenum, const void*) {
  if (g_emg) {
    ++g_emg->tex_sub_calls;
    if (g_emg->fail_tex_sub_err != 0u) {
      g_emg->gl_err = g_emg->fail_tex_sub_err;
    }
  }
}
void PAL_GL_APIENTRY emg_fbt(pal::gpu::GLenum, pal::gpu::GLenum, pal::gpu::GLenum,
                             pal::gpu::GLuint, pal::gpu::GLint) {}
pal::gpu::GLenum PAL_GL_APIENTRY emg_cfb(pal::gpu::GLenum) {
  return g_emg ? g_emg->fbo_status : pal::gpu::kGlFramebufferComplete;
}
void PAL_GL_APIENTRY emg_rp(pal::gpu::GLint, pal::gpu::GLint, pal::gpu::GLsizei w,
                            pal::gpu::GLsizei h, pal::gpu::GLenum, pal::gpu::GLenum, void* data) {
  std::memset(data, 0x33, static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
}
void PAL_GL_APIENTRY emg_b1(pal::gpu::GLuint) {}
void PAL_GL_APIENTRY emg_del1(pal::gpu::GLuint id) {
  if (g_emg && id != 0u) g_emg->live_objects.erase(id);
}
void PAL_GL_APIENTRY emg_draw(pal::gpu::GLenum, pal::gpu::GLint, pal::gpu::GLsizei) {
  if (g_emg) {
    ++g_emg->draw_calls;
    g_emg->last_draw_tex0 = g_emg->bound_tex[0];
    g_emg->last_draw_tex1 = g_emg->bound_tex[1];
    g_emg->last_draw_active_unit = g_emg->active_tex_unit;
    g_emg->last_draw_overlay_active = g_emg->last_overlay_active;
  }
}
pal::gpu::GLuint PAL_GL_APIENTRY emg_cs(pal::gpu::GLenum) {
  if (g_emg && g_emg->fail_create_shader) return 0u;
  const pal::gpu::GLuint id = g_emg ? g_emg->next_id++ : 1u;
  if (g_emg) g_emg->live_objects.insert(id);
  return id;
}
void PAL_GL_APIENTRY emg_ss(pal::gpu::GLuint, pal::gpu::GLsizei,
                            const pal::gpu::GLchar* const*, const pal::gpu::GLint*) {}
void PAL_GL_APIENTRY emg_gsiv(pal::gpu::GLuint, pal::gpu::GLenum p, pal::gpu::GLint* out) {
  *out = (p == pal::gpu::kGlCompileStatus && g_emg) ? g_emg->compile_ok : 8;
}
void PAL_GL_APIENTRY emg_log(pal::gpu::GLuint, pal::gpu::GLsizei m, pal::gpu::GLsizei* l,
                             pal::gpu::GLchar* buf) {
  if (m > 0) std::snprintf(buf, static_cast<std::size_t>(m), "err");
  if (l) *l = 3;
}
pal::gpu::GLuint PAL_GL_APIENTRY emg_cp() {
  if (g_emg && g_emg->fail_create_prog) return 0u;
  const pal::gpu::GLuint id = g_emg ? g_emg->next_id++ : 1u;
  if (g_emg) g_emg->live_objects.insert(id);
  return id;
}
void PAL_GL_APIENTRY emg_at(pal::gpu::GLuint, pal::gpu::GLuint) {}
void PAL_GL_APIENTRY emg_gpiv(pal::gpu::GLuint, pal::gpu::GLenum p, pal::gpu::GLint* out) {
  *out = (p == pal::gpu::kGlLinkStatus && g_emg) ? g_emg->link_ok : 8;
}
pal::gpu::GLint PAL_GL_APIENTRY emg_gu(pal::gpu::GLuint, const pal::gpu::GLchar* name) {
  if (name != nullptr) {
    const std::string_view sv(name);
    if (sv == "u_overlay_active") return 13;
    if (sv == "u_overlay") return 12;
    if (sv == "u_frame") return 11;
  }
  return 1;
}
void PAL_GL_APIENTRY emg_u1(pal::gpu::GLint loc, pal::gpu::GLint val) {
  if (g_emg && loc == 13) {
    g_emg->last_overlay_active = val;
  }
}
void PAL_GL_APIENTRY emg_u2(pal::gpu::GLint, pal::gpu::GLint, pal::gpu::GLint) {}

void* ext_mock_gl_proc(const char* name) {
  const std::string_view sv(name);
  if (sv == "glGetString") return reinterpret_cast<void*>(&emg_get_string);
  if (sv == "glGetIntegerv") return reinterpret_cast<void*>(&emg_get_iv);
  if (sv == "glGetError") return reinterpret_cast<void*>(&emg_get_error);
  if (sv == "glEnable" || sv == "glDisable") return reinterpret_cast<void*>(&emg_noop_e);
  if (sv == "glActiveTexture") return reinterpret_cast<void*>(&emg_active_tex);
  if (sv == "glViewport") return reinterpret_cast<void*>(&emg_vp);
  if (sv == "glScissor") return reinterpret_cast<void*>(&emg_scissor);
  if (sv == "glClearColor") return reinterpret_cast<void*>(&emg_cc);
  if (sv == "glClear") return reinterpret_cast<void*>(&emg_clr);
  if (sv == "glPixelStorei") return reinterpret_cast<void*>(&emg_ps);
  if (sv == "glGenTextures") return reinterpret_cast<void*>(&emg_gen_tex);
  if (sv == "glGenFramebuffers" || sv == "glGenVertexArrays") return reinterpret_cast<void*>(&emg_gen);
  if (sv == "glDeleteTextures" || sv == "glDeleteFramebuffers" || sv == "glDeleteVertexArrays") return reinterpret_cast<void*>(&emg_del);
  if (sv == "glBindTexture") return reinterpret_cast<void*>(&emg_bind_tex);
  if (sv == "glBindFramebuffer") return reinterpret_cast<void*>(&emg_b2);
  if (sv == "glTexParameteri") return reinterpret_cast<void*>(&emg_tp);
  if (sv == "glTexImage2D") return reinterpret_cast<void*>(&emg_ti);
  if (sv == "glTexSubImage2D") return reinterpret_cast<void*>(&emg_ts);
  if (sv == "glFramebufferTexture2D") return reinterpret_cast<void*>(&emg_fbt);
  if (sv == "glCheckFramebufferStatus") return reinterpret_cast<void*>(&emg_cfb);
  if (sv == "glReadPixels") return reinterpret_cast<void*>(&emg_rp);
  if (sv == "glDeleteShader" || sv == "glDeleteProgram") return reinterpret_cast<void*>(&emg_del1);
  if (sv == "glBindVertexArray" || sv == "glCompileShader" ||
      sv == "glLinkProgram" || sv == "glUseProgram") return reinterpret_cast<void*>(&emg_b1);
  if (sv == "glDrawArrays") return reinterpret_cast<void*>(&emg_draw);
  if (sv == "glCreateShader") return reinterpret_cast<void*>(&emg_cs);
  if (sv == "glShaderSource") return reinterpret_cast<void*>(&emg_ss);
  if (sv == "glGetShaderiv") return reinterpret_cast<void*>(&emg_gsiv);
  if (sv == "glGetShaderInfoLog" || sv == "glGetProgramInfoLog") return reinterpret_cast<void*>(&emg_log);
  if (sv == "glCreateProgram") return reinterpret_cast<void*>(&emg_cp);
  if (sv == "glAttachShader") return reinterpret_cast<void*>(&emg_at);
  if (sv == "glGetProgramiv") return reinterpret_cast<void*>(&emg_gpiv);
  if (sv == "glGetUniformLocation") return reinterpret_cast<void*>(&emg_gu);
  if (sv == "glUniform1i") return reinterpret_cast<void*>(&emg_u1);
  if (sv == "glUniform2i") return reinterpret_cast<void*>(&emg_u2);
  return nullptr;
}

void test_vfs_manifest_cheats_gpu_upscaler_cli() {
  using namespace pal;

  ExtTempDir td("pal_vfs_ext");
  const auto gdir = td.path / "game";
  const auto sdir = td.path / "save";
  std::filesystem::create_directories(gdir / "SAVES");
  std::filesystem::create_directories(sdir / "SAVES");
  ext_write_bytes(gdir / "COPYME.DAT", {1, 2, 3, 4});
  ext_write_bytes(gdir / "SAVES" / "3.RPG", {5, 6, 7});
  ext_write_bytes(sdir / "SAVES" / "4.RPG", {8, 9});
  ext_write_bytes(sdir / "EMPTY.RPG", {});
  std::error_code ec;
  std::filesystem::create_symlink(gdir / "COPYME.DAT", gdir / "SYMLINK.DAT", ec);
  std::filesystem::create_symlink(gdir / "COPYME.DAT", sdir / "SYMW.DAT", ec);

  std::string err;
  std::vector<EmbeddedRawFile> eraw = {{"EMBWR.DAT", {9, 8, 7}}};
  auto evfs = EmbeddedGameVfs::from_raw_files(eraw, &err);
  CaseInsensitiveVfs vfs(gdir, sdir, evfs);

  // Symlink rejected on read & write
  EXT_TRUE(!vfs.resolve_for_read("SYMLINK.DAT").has_value());
  EXT_TRUE(!vfs.resolve_for_write("SYMW.DAT", true).has_value());
  // CoW copy from root_dir & from embedded_vfs
  auto cow_disk = vfs.resolve_for_write("COPYME.DAT", false);
  EXT_TRUE(cow_disk.has_value() && cow_disk->parent_path() == sdir);
  auto cow_emb = vfs.resolve_for_write("EMBWR.DAT", false);
  EXT_TRUE(cow_emb.has_value() && cow_emb->parent_path() == sdir);
  EXT_TRUE(!vfs.resolve_for_write("MISSING.DAT", false).has_value());

  // Materialize memory override on write (non-truncate & truncate)
  vfs.set_memory_override("OV1.DAT", {'X', 'Y'});
  auto mov1 = vfs.resolve_for_write("OV1.DAT", false);
  EXT_TRUE(mov1.has_value() && std::filesystem::exists(*mov1));
  vfs.set_memory_override("OV2.DAT", {'Z'});
  auto mov2 = vfs.resolve_for_write("OV2.DAT", true);
  EXT_TRUE(mov2.has_value());
  vfs.clear_all_memory_overrides();

  // stage_bookmark_save from save_dir index, explicit path, rel path, empty file
  EXT_TRUE(vfs.stage_bookmark_save("4", &err));
  EXT_TRUE(vfs.stage_bookmark_save(util::path_to_utf8(gdir / "SAVES" / "3.RPG"), &err));
  EXT_TRUE(vfs.stage_bookmark_save("SAVES/3.RPG", &err));
  EXT_TRUE(!vfs.stage_bookmark_save("NONEXIST.RPG", &err));
  EXT_TRUE(!vfs.stage_bookmark_save(util::path_to_utf8(sdir / "EMPTY.RPG"), &err));

  // Wildcard & subdirectory find_matching
  EXT_TRUE(!vfs.find_matching("*.*").empty());
  EXT_TRUE(!vfs.find_matching("C?PY*.D*").empty());
  EXT_TRUE(vfs.find_matching("C?Z").empty());
  EXT_TRUE(vfs.find_matching("SAVES/*.RPG").size() >= 2u);
  EXT_TRUE(vfs.find_matching("../BAD.*").empty());
  EXT_TRUE(vfs.find_matching(".").empty());
  EXT_TRUE(!vfs.find_matching("").empty());

  // EmbeddedGameVfs negative validation paths
  EmbeddedPackedArchive bad{};
  EXT_TRUE(EmbeddedGameVfs::from_packed(bad, &err) == nullptr);
  EmbeddedFileDesc fdesc{"A.DAT", 0, 1};
  bad.files = &fdesc; bad.file_count = 1;
  EXT_TRUE(EmbeddedGameVfs::from_packed(bad, &err) == nullptr);
  const std::uint8_t junk[4] = {1, 2, 3, 4};
  bad.compressed_data = junk; bad.compressed_size = 4; bad.uncompressed_size = 4;
  EXT_TRUE(EmbeddedGameVfs::from_packed(bad, &err) == nullptr);

  EmbeddedGameVfs::OwnedPackedArchive packed;
  EXT_TRUE(!EmbeddedGameVfs::pack_raw_files({}, packed, &err));
  EXT_TRUE(EmbeddedGameVfs::from_raw_files({}, &err) == nullptr);
  for (const char* bad_name : {"", "A.B.C", "TOOLONGNAME.TXT", "A.TOOLONG",
                               "CON.DAT", "EMMXXXX0", "A .DAT", "A/B.DAT"}) {
    std::vector<EmbeddedRawFile> bf = {{bad_name, {1}}};
    EXT_TRUE(!EmbeddedGameVfs::pack_raw_files(bf, packed, &err));
  }
  std::vector<EmbeddedRawFile> ok_f = {{"GOOD.DAT", {1, 2, 3}}};
  EXT_TRUE(EmbeddedGameVfs::pack_raw_files(ok_f, packed, &err));
  // Mutate desc to null / bad name / OOB slice / duplicate
  auto v_null = packed.view;
  EmbeddedFileDesc d_null{nullptr, 0, 1};
  v_null.files = &d_null;
  EXT_TRUE(EmbeddedGameVfs::from_packed(v_null, &err) == nullptr);
  auto v_badn = packed.view;
  EmbeddedFileDesc d_badn{"BAD..DAT", 0, 1};
  v_badn.files = &d_badn;
  EXT_TRUE(EmbeddedGameVfs::from_packed(v_badn, &err) == nullptr);
  auto v_oob = packed.view;
  EmbeddedFileDesc d_oob{"GOOD.DAT", 0, 999};
  v_oob.files = &d_oob;
  EXT_TRUE(EmbeddedGameVfs::from_packed(v_oob, &err) == nullptr);
  auto v_dup = packed.view;
  EmbeddedFileDesc d_dup[2] = {{"GOOD.DAT", 0, 1}, {"good.dat", 1, 1}};
  v_dup.files = d_dup; v_dup.file_count = 2;
  EXT_TRUE(EmbeddedGameVfs::from_packed(v_dup, &err) == nullptr);
  EXT_TRUE(!evfs->contains_file("sub/file.dat"));
  EXT_TRUE(evfs->find_file("sub/file.dat").empty());
  EXT_TRUE(evfs->find_file("NOPE.DAT").empty());

  // game_manifest: multi-block SHA-256 + pal_game_dir.txt hint + SHA mismatch
  std::vector<std::uint8_t> msg60(60, 'a');
  EXT_EQ(sha256_hex(msg60).size(), 64u);
  std::vector<std::uint8_t> msg130(130, 'b');
  EXT_EQ(sha256_hex(msg130).size(), 64u);

  const auto mdir = td.path / "manifest_dir";
  std::filesystem::create_directories(mdir);
  ext_write_bytes(mdir / "SETUP.DAT", std::vector<std::uint8_t>(20, 0x01));
  ext_write_bytes(mdir / "WORD.DAT", std::vector<std::uint8_t>(5650, 0x00));  // exact size, wrong SHA
  ext_write_bytes(mdir / "PAL!.EXE", std::vector<std::uint8_t>(102831, 0x00));
  const auto hint_dir = td.path / "exe_holder";
  std::filesystem::create_directories(hint_dir);
  {
    std::ofstream hofs(hint_dir / "pal_game_dir.txt");
    hofs << util::path_to_utf8(mdir) << "\n";
  }
  const auto mchk = resolve_and_verify_game_dir("", hint_dir / "pal-linux");
  EXT_TRUE(!mchk.ok && !mchk.errors.empty());

  // CheatEngine: .RPG on_file_io + MUS.MKF DGROUP New Game anchoring + set_config + reset
  {
    std::vector<std::uint8_t> ram(0xA0000u, 0u);
    constexpr std::uint32_t kDgroup = 0x20000u;
    std::memcpy(ram.data() + kDgroup + 0x11D0u, "MUS.MKF", 7);
    ext_write_le32(ram.data() + kDgroup + 0x0E08u, 250u);  // dwCash
    // QuickBASIC AllExperience descriptor at DGROUP+0x0862 -> 0x3400:0x0000
    ext_write_le16(ram.data() + kDgroup + 0x0862u + 0x02u, 0x3400u);
    ext_write_le16(ram.data() + kDgroup + 0x0862u + 0x0Au, 0x0000u);
    ext_write_le32(ram.data() + 0x34000u, 100u);
    constexpr std::uint32_t kRoles = 0x35000u;
    for (int i = 0; i < 6; ++i) {
      ext_write_le16(ram.data() + kRoles + 3u * 12u + i * 2, CheatEngine::kHeroNameIds[static_cast<std::size_t>(i)]);
      ext_write_le16(ram.data() + kRoles + 6u * 12u + i * 2, 5u);
      ext_write_le16(ram.data() + kRoles + 7u * 12u + i * 2, 100u);
      ext_write_le16(ram.data() + kRoles + 8u * 12u + i * 2, 50u);
    }
    CheatConfig cc;
    cc.inf_cash = true;
    cc.inf_hp = true;
    cc.xp_mult = 4;
    CheatEngine ce(cc);
    XmsManager xms;
    Keyboard8042 kbd;
    ce.tick(ram.data(), ram.size(), xms, kbd, 0x0400u);
    EXT_TRUE(ce.anchored());
    EXT_EQ(ext_read_le32(ram.data() + kDgroup + 0x0E08u), 9999999u);
    ext_write_le32(ram.data() + 0x34000u, 125u);
    ce.tick(ram.data(), ram.size(), xms, kbd, 0x0400u);
    EXT_EQ(ext_read_le32(ram.data() + 0x34000u), 200u);

    // .RPG load observation via on_file_io
    ce.reset();
    cc.all_items = true;
    cc.inf_items = true;
    ce.set_config(cc);
    constexpr std::uint32_t kSave = 0x40000u;
    std::memcpy(ram.data() + kSave + CheatEngine::kSaveOffPlayerRoles,
                ram.data() + kRoles, CheatEngine::kPlayerRolesBytes);
    ce.on_file_io("1.RPG", false, 0u, kSave, 0x1000u, ram.data(), ram.size());
    EXT_TRUE(ce.anchored());
    ce.tick(ram.data(), ram.size(), xms, kbd, 0x0400u);
    EXT_EQ(ext_read_le16(ram.data() + kSave + CheatEngine::kSaveOffInventory + 2u), 99u);
  }

  // PixelUpscaler: canvas disabled/enabled, normalize_dirty_rects, 1x/2x/4x glyph compositing, internal workers
  {
    std::vector<UpscaleDirtyRect> norm_out;
    const std::vector<UpscaleDirtyRect> raw = {
        {false, false, 0, 0, 10, 10},
        {true, false, -5, -5, 25, 25},
        {true, false, 10, 0, 20, 20},
        {true, false, 0, 20, 30, 10},
    };
    const auto bbox = normalize_dirty_rects(raw, 320, 200, norm_out);
    EXT_TRUE(bbox.has_changes && !norm_out.empty());

    VgaMode13Video vid;
    GlyphLayer4x gl;
    std::array<std::uint8_t, 30> bits{};
    bits.fill(0xAAu);
    for (int r = 0; r < 15; ++r) {
      for (int c = 0; c < 15; ++c) {
        vid.vram_write8(static_cast<std::uint32_t>((16 + r) * 320 + (16 + c)), 0x0Fu);
      }
    }
    gl.on_big5_glyph_15x15(16, 16, bits, 0x0Fu, true, 0u, 0xA000u, vid);
    vid.latch_frame();
    gl.sync_and_latch(vid);

    PixelUpscaler up(2);  // Uses internal worker threads (no external ThreadPool)
    up.set_canvas_enabled(false);
    EXT_TRUE(!up.canvas_enabled());
    up.set_canvas_enabled(true);
    for (UpscaleMode mode : {UpscaleMode::Nearest, UpscaleMode::Sharp2x,
                             UpscaleMode::Sharp4x, UpscaleMode::Scale2x,
                             UpscaleMode::Xbr2x, UpscaleMode::Xbr4x}) {
      up.set_mode(mode);
      const auto dr = up.upscale_from_video(vid, &gl, true);
      EXT_TRUE(dr.has_changes);
    }
    // Zero-change fast path
    const auto noop_dr = up.upscale_from_video(vid, &gl, false);
    EXT_TRUE(!noop_dr.has_changes);
    UpscaleMode dummy_m = UpscaleMode::Nearest;
    EXT_TRUE(!PixelUpscaler::parse_mode("invalid_mode", dummy_m));
  }

  // FrameMailbox, GpuFrameMailbox, GlRenderer incremental & error paths
  {
    FrameMailbox fm;
    EXT_TRUE(!FrameMailbox::tile_output_rect(-1, 1, 320, 200).has_changes);
    EXT_TRUE(FrameMailbox::tile_output_rect(0, 2, 640, 400).has_changes);
    std::vector<std::uint32_t> argb(320 * 200, 0xFF223344u);
    UpscaleDirtyRect full{true, true, 0, 0, 320, 200};
    fm.publish(argb, 320, 200, UpscaleMode::Nearest,
               std::span<const UpscaleDirtyRect>(&full, 1), HostStatus{}, FrameProfileRow{});
    EXT_TRUE(fm.acquire() != nullptr);
    EXT_TRUE(fm.acquire() == nullptr);
    EXT_TRUE(fm.current_acquired() != nullptr);
    // Partial dirty rects across 2 stacked rows -> vertical merge
    UpscaleDirtyRect part[2] = {{true, false, 0, 0, 16, 16}, {true, false, 0, 16, 16, 16}};
    fm.publish(argb, 320, 200, UpscaleMode::Nearest, part, HostStatus{}, FrameProfileRow{});
    const auto* sl = fm.acquire();
    EXT_TRUE(sl != nullptr);
    std::vector<UpscaleDirtyRect> ch;
    EXT_TRUE(FrameMailbox::changed_rects(*sl, 1u, ch) == 16u * 32u);
    // Timeout & notify_waiters
    EXT_TRUE(!fm.wait_for_fresh_until(std::chrono::steady_clock::now() + std::chrono::milliseconds(1)));
    fm.notify_waiters();
    EXT_TRUE(!fm.wait_for_fresh_until(std::chrono::steady_clock::now() + std::chrono::milliseconds(1)));

    // GpuFrameMailbox + GlRenderer incremental & error paths
    VgaMode13Video vid;
    GlyphLayer4x gl;
    std::array<std::uint8_t, 30> bits{};
    bits.fill(0x55u);
    for (int r = 0; r < 15; ++r) {
      for (int c = 0; c < 15; ++c) {
        vid.vram_write8(static_cast<std::uint32_t>((16 + r) * 320 + (16 + c)), 0x0Fu);
      }
    }
    gl.on_big5_glyph_15x15(16, 16, bits, 0x0Fu, true, 0u, 0xA000u, vid);
    vid.latch_frame();
    gl.sync_and_latch(vid);

    GpuFrameMailbox gfm;
    auto make_gvi = [&](UpscaleMode mode) {
      return GpuVideoInput{
          .src_w = 320, .src_h = 200, .mode = mode,
          .vram = vid.latched_vram().data(),
          .vram_tile_gen = vid.latched_vram_tile_gen().data(),
          .palette_argb = &vid.latched_palette_argb(),
          .palette_gen = vid.palette_generation(),
          .glyph_tiles = vid.latched_glyph_tiles().data(),
          .glyph_tile_gen = vid.latched_glyph_tile_gen().data(),
          .glyph_gen = vid.latched_glyph_generation(),
          .glyph_mask = vid.latched_glyph_mask().data(),
          .glyph_active = vid.latched_has_glyph_mask(),
      };
    };
    auto make_gti = [&](bool active) {
      return GpuTextInput{
          .active = active,
          .text_4x_argb = gl.latched_argb().data(),
          .text_tile_gen = gl.latched_tile_gen().data(),
          .text_gen = gl.generation(),
      };
    };

    ExtMockGlState st;
    g_emg = &st;
    gpu::GlProcs procs;
    EXT_TRUE(procs.load(&ext_mock_gl_proc));
    gpu::GlRenderer rend;
    std::string gerr;

    // Init failure paths (each must leak zero GL handles!)
    st.max_tex = 1024;
    EXT_TRUE(!rend.init(procs, &gerr));
    EXT_EQ(st.live_objects.size(), 0u);
    st.max_tex = 4096;
    st.fail_create_shader = 1;
    EXT_TRUE(!rend.init(procs, &gerr));
    EXT_EQ(st.live_objects.size(), 0u);
    st.fail_create_shader = 0;
    st.fail_create_prog = 1;
    EXT_TRUE(!rend.init(procs, &gerr));
    EXT_EQ(st.live_objects.size(), 0u);
    st.fail_create_prog = 0;
    st.fail_tex_err = 0x0502u;
    EXT_TRUE(!rend.init(procs, &gerr));
    EXT_EQ(st.live_objects.size(), 0u);
    st.fail_tex_err = 0;
    st.gl_err = 0;
    EXT_TRUE(rend.init(procs, &gerr));

    // ensure_text_texture() glTexImage2D failure must delete leaked texture cleanly
    st.fail_tex_err = 0x0505u;
    gfm.publish(make_gvi(UpscaleMode::Xbr4x), make_gti(true), true, HostStatus{}, FrameProfileRow{});
    EXT_TRUE(!rend.upload_and_compose(*gfm.acquire()).ok);
    st.fail_tex_err = 0;
    st.gl_err = 0;

    // Frame 1: full compose with text active
    gfm.publish(make_gvi(UpscaleMode::Xbr4x), make_gti(true), true, HostStatus{}, FrameProfileRow{});
    const auto* s1 = gfm.acquire();
    EXT_TRUE(s1 != nullptr);
    auto r1 = rend.upload_and_compose(*s1);
    EXT_TRUE(r1.ok && r1.recomposed);

    // Frame 2: zero changes -> recomposed == false!
    gfm.publish(make_gvi(UpscaleMode::Xbr4x), make_gti(true), false, HostStatus{}, FrameProfileRow{});
    const auto* s2 = gfm.acquire();
    auto r2 = rend.upload_and_compose(*s2);
    EXT_TRUE(r2.ok && !r2.recomposed);

    // Frame 3: matching 15x15 VRAM + live Big5 text update -> scissored partial Pass 1 + text upload!
    for (int r = 0; r < 15; ++r) {
      for (int c = 0; c < 15; ++c) {
        vid.vram_write8(static_cast<std::uint32_t>((100 + r) * 320 + (100 + c)), 0x77u);
      }
    }
    gl.on_big5_glyph_15x15(100, 100, bits, 0x77u, false, 0u, 0xA000u, vid);
    vid.latch_frame();
    gl.sync_and_latch(vid);
    EXT_TRUE(gl.has_active_glyphs());
    st.scissor_calls = 0;
    st.tex_sub_calls = 0;
    gfm.publish(make_gvi(UpscaleMode::Xbr4x), make_gti(true), false, HostStatus{}, FrameProfileRow{});
    const auto* s3 = gfm.acquire();
    auto r3 = rend.upload_and_compose(*s3);
    EXT_TRUE(r3.ok && r3.recomposed && st.scissor_calls > 0 && st.tex_sub_calls > 0);

    // Frame 4: deactivate text (bumps text_epoch_), then re-activate & switch mode to Nearest
    gfm.publish(make_gvi(UpscaleMode::Nearest), make_gti(false), false, HostStatus{}, FrameProfileRow{});
    EXT_TRUE(rend.upload_and_compose(*gfm.acquire()).ok);
    gfm.publish(make_gvi(UpscaleMode::Sharp4x), make_gti(false), false, HostStatus{}, FrameProfileRow{});
    EXT_TRUE(rend.upload_and_compose(*gfm.acquire()).ok);
    gfm.publish(make_gvi(UpscaleMode::Scale2x), make_gti(true), false, HostStatus{}, FrameProfileRow{});
    EXT_TRUE(rend.upload_and_compose(*gfm.acquire()).ok);
    gfm.publish(make_gvi(UpscaleMode::Xbr2x), make_gti(true), false, HostStatus{}, FrameProfileRow{});
    EXT_TRUE(rend.upload_and_compose(*gfm.acquire()).ok);

    // Zero drawable present & uninitialized readback fail + zero handle leaks on shutdown
    rend.present(0, 0, 0, 0, 0, 0);
    gfm.notify_waiters();
    EXT_TRUE(!gfm.wait_for_fresh_until(std::chrono::steady_clock::now() + std::chrono::milliseconds(1)));
    rend.shutdown();
    EXT_EQ(st.live_objects.size(), 0u);
    std::vector<std::uint32_t> rb;
    EXT_TRUE(!rend.readback_composed_argb(rb));
    g_emg = nullptr;
  }

  // RuntimeCli: --help, embedded archive valid & corrupt, verify_manifest fail
  {
    std::ostringstream out, err_s;
    EXT_EQ(run_runtime_cli({"pal-linux", "--help"}, "pal-linux",
                           td.path / "pal-linux", out, err_s, false),
           0);
    EXT_TRUE(out.str().find("--cheat-preset") != std::string::npos);

    // Verify manifest failure path
    out.str(""); err_s.str("");
    EXT_EQ(run_runtime_cli({"pal-linux", "--game-dir", util::path_to_utf8(gdir),
                            "--headless-script", "quit"},
                           "pal-linux", td.path / "pal-linux", out, err_s, true),
           1);
    EXT_TRUE(err_s.str().find("verification failed") != std::string::npos);

    // Valid embedded archive headless boot!
    const std::vector<std::uint8_t> exit_com = {0xB8u, 0x00u, 0x4Cu, 0xCDu, 0x21u};
    std::vector<EmbeddedRawFile> erf = {{"PAL!.EXE", exit_com}};
    EmbeddedGameVfs::OwnedPackedArchive emb_pack;
    EXT_TRUE(EmbeddedGameVfs::pack_raw_files(erf, emb_pack, &err));
    out.str(""); err_s.str("");
    EXT_EQ(run_runtime_cli({"pal-linux", "--headless-script", "frames:2;quit"},
                           "pal-linux", td.path / "pal-linux", out, err_s, true,
                           &emb_pack.view),
           0);

    // Corrupt embedded archive -> returns 1
    auto bad_view = emb_pack.view;
    bad_view.uncompressed_crc32 ^= 0xDEADBEEFu;
    out.str(""); err_s.str("");
    EXT_EQ(run_runtime_cli({"pal-linux", "--headless-script", "quit"},
                           "pal-linux", td.path / "pal-linux", out, err_s, true,
                           &bad_view),
           1);
  }
}

std::vector<std::uint8_t> ext_make_mkf(
    const std::vector<std::vector<std::uint8_t>>& chunks) {
  const std::size_t n = chunks.size();
  const std::size_t table_bytes = (n + 1u) * 4u;
  std::vector<std::uint8_t> out(table_bytes, 0u);
  std::uint32_t cur = static_cast<std::uint32_t>(table_bytes);
  for (std::size_t i = 0u; i < n; ++i) {
    pal::util::write_le32(out.data() + i * 4u, cur);
    out.insert(out.end(), chunks[i].begin(), chunks[i].end());
    cur += static_cast<std::uint32_t>(chunks[i].size());
  }
  pal::util::write_le32(out.data() + n * 4u, cur);
  return out;
}

// Synthetic SSS.MKF covering Tier 1 (curated), Tier 2a/2b/2c (forward/backward/
// EnterScript + safe-tile clamping), Tier 3a/3b (skipping invalid events, safe
// tile clamping, empty slice, all-invalid slice), unplayable scene 20, and
// curated scene 23 (Suzhou).
std::vector<std::uint8_t> ext_build_synth_sss_mkf() {
  // 6 event objects (32 bytes each):
  //   0 (scene 15): (2032, 2040) -> tile (63,127,1) -> clamped to (57,121,1)
  //   1 (scene 17): (16, 8)      -> tile (0,0,1)    -> clamped to (5,7,1)
  //   2 (scene 18): (0, 0)       -> invalid, skipped
  //   3 (scene 18): (2048, 500)  -> out of <2048 bounds, skipped
  //   4 (scene 18): (640, 480)   -> valid tile (20,30,0)
  //   5 (scene 19): (0, 100)     -> invalid, skipped -> center fallback (32,64,0)
  std::vector<std::uint8_t> chunk0_events(6u * 32u, 0u);
  auto set_ev = [&](std::size_t idx, std::uint16_t ex, std::uint16_t ey) {
    pal::util::write_le16(chunk0_events.data() + idx * 32u + 2u, ex);
    pal::util::write_le16(chunk0_events.data() + idx * 32u + 4u, ey);
  };
  set_ev(0u, 2032u, 2040u);
  set_ev(1u, 16u, 8u);
  set_ev(2u, 0u, 0u);
  set_ev(3u, 2048u, 500u);
  set_ev(4u, 640u, 480u);
  set_ev(5u, 0u, 100u);

  // 25 entries: scenes 1..24 + sentinel scene 25 (23 playable; scene 20 map=0).
  constexpr std::size_t kNumSynthScenes = 25u;
  std::vector<std::uint8_t> chunk1_scenes(kNumSynthScenes * 8u, 0u);
  auto set_scene = [&](std::uint16_t sc, std::uint16_t map_id,
                       std::uint16_t enter_script, std::uint16_t ev_idx) {
    const std::size_t off = static_cast<std::size_t>(sc - 1u) * 8u;
    pal::util::write_le16(chunk1_scenes.data() + off + 0u, map_id);
    pal::util::write_le16(chunk1_scenes.data() + off + 2u, enter_script);
    pal::util::write_le16(chunk1_scenes.data() + off + 4u, 0u);
    pal::util::write_le16(chunk1_scenes.data() + off + 6u, ev_idx);
  };
  for (std::uint16_t sc = 1u; sc <= 15u; ++sc) {
    set_scene(sc, static_cast<std::uint16_t>(100u + sc), 0u, 0u);
  }
  set_scene(1u, 12u, 1u, 0u);     // Curated Yuhang Inn with EnterScript
  set_scene(8u, 108u, 0u, 0u);    // Tier 3b empty event slice [0,0) -> (32,64,0)
  set_scene(9u, 109u, 0u, 0u);    // Tier 2 min clamp (0,0,0) -> (5,7,0)
  set_scene(10u, 110u, 0u, 0u);   // Tier 2a forward 0x0059 -> 0x0046 + 0x0043
  set_scene(12u, 112u, 0u, 0u);   // Tier 2b backward 0x0046 -> 0x0059
  set_scene(13u, 113u, 0u, 0u);   // Tier 2 max clamp (63,127,1) -> (57,121,1)
  set_scene(14u, 114u, 10u, 0u);  // Tier 2c EnterScript 0x0046 + 0x0043
  set_scene(15u, 115u, 0u, 0u);   // Tier 3 max clamp slice [0,1)
  set_scene(16u, 116u, 0u, 1u);   // Curated Fairy Island
  set_scene(17u, 117u, 0u, 1u);   // Tier 3 min clamp slice [1,2)
  set_scene(18u, 118u, 0u, 2u);   // Tier 3a skip invalid 2,3 -> valid 4 (20,30,0)
  set_scene(19u, 119u, 0u, 5u);   // Tier 3b all-invalid slice [5,6) -> (32,64,0)
  set_scene(20u, 0u, 0u, 6u);     // Unplayable (map_id == 0)
  for (std::uint16_t sc = 21u; sc <= 24u; ++sc) {
    set_scene(sc, static_cast<std::uint16_t>(100u + sc), 0u, 6u);
  }
  set_scene(23u, 123u, 1u, 6u);   // Curated Suzhou City
  set_scene(25u, 0u, 0u, 6u);     // Sentinel

  // Chunk 4 scripts (8 bytes each: op, p1, p2, p3).
  std::vector<std::uint8_t> chunk4_scripts(24u * 8u, 0u);
  auto set_scr = [&](std::size_t idx, std::uint16_t op, std::uint16_t p1,
                     std::uint16_t p2, std::uint16_t p3) {
    std::uint8_t* p = chunk4_scripts.data() + idx * 8u;
    pal::util::write_le16(p + 0u, op);
    pal::util::write_le16(p + 2u, p1);
    pal::util::write_le16(p + 4u, p2);
    pal::util::write_le16(p + 6u, p3);
  };
  // Script 2..4: ChangeScene(10) -> SetPartyPos(25, 44, 1) -> PlayMusic(42)
  set_scr(2u, 0x0059u, 10u, 0u, 0u);
  set_scr(3u, 0x0046u, 25u, 44u, 1u);
  set_scr(4u, 0x0043u, 42u, 0u, 0u);
  // Script 6..8: SetPartyPos(28, 56, 0) -> PlayMusic(45) -> ChangeScene(12)
  set_scr(6u, 0x0046u, 28u, 56u, 0u);
  set_scr(7u, 0x0043u, 45u, 0u, 0u);
  set_scr(8u, 0x0059u, 12u, 0u, 0u);
  // Script 10..12: EnterScript for scene 14: SetPartyPos(30, 60, 1) + PlayMusic(49) + End
  set_scr(10u, 0x0046u, 30u, 60u, 1u);
  set_scr(11u, 0x0043u, 49u, 0u, 0u);
  set_scr(12u, 0x0000u, 0u, 0u, 0u);
  // Script 14..15: ChangeScene(9) -> SetPartyPos(0, 0, 0) (min safe clamp)
  set_scr(14u, 0x0059u, 9u, 0u, 0u);
  set_scr(15u, 0x0046u, 0u, 0u, 0u);
  // Script 17..18: ChangeScene(13) -> SetPartyPos(63, 127, 1) (max safe clamp)
  set_scr(17u, 0x0059u, 13u, 0u, 0u);
  set_scr(18u, 0x0046u, 63u, 127u, 1u);

  return ext_make_mkf({chunk0_events, chunk1_scenes, {}, {}, chunk4_scripts});
}

// Synthetic DOS .COM containing PAL!.EXE (pals_layout=false) or PALS!.EXE
// (pals_layout=true, +0x4C/+0x50 DGROUP shift) overworld loop & mock reload stub.
std::vector<std::uint8_t> ext_build_synth_overworld_com(bool pals_layout,
                                                        bool include_sig = true) {
  const std::uint16_t num_scene_off = pals_layout ? 0x0E12u : 0x0DC6u;
  const std::uint16_t next_scene_off = pals_layout ? 0x0E14u : 0x0DC8u;
  const std::uint16_t reload_flags_off = pals_layout ? 0x0E9Au : 0x0E4Eu;

  std::vector<std::uint8_t> com(0x1600u, 0x90u);
  const std::uint8_t entry[] = {
      0xB8u, 0x13u, 0x00u,                    // mov ax, 0x0013
      0xCDu, 0x10u,                           // int 0x10 (enter VGA Mode 13h)
      0xFAu,                                  // cli
      0x31u, 0xC0u,                           // xor ax, ax
      0x8Eu, 0xC0u,                           // mov es, ax
      0x26u, 0xC7u, 0x06u, 0x20u, 0x00u, 0x00u, 0x01u,  // es:[0020] = 0100h
      0x8Cu, 0xC8u,                           // mov ax, cs
      0x05u, 0x10u, 0x00u,                    // add ax, 0x0010 (load_seg)
      0x26u, 0xA3u, 0x22u, 0x00u,             // mov es:[0022], ax
      0xFBu,                                  // sti
      0xB8u, 0x00u, 0x30u,                    // mov ax, 0x3000
      0x8Eu, 0xD8u,                           // mov ds, ax
      0xE9u, 0x86u, 0x0Cu,                    // jmp +0x0C86 (0x0123 + 0x0C86 = 0x0DA9)
  };
  std::memcpy(com.data() + 0x0000u, entry, sizeof(entry));
  // CS:0x0200 (file off 0x0100): PIC EOI + iret, followed by kPalTickSig.
  const std::uint8_t int08_isr[] = {
      0x50u, 0xB0u, 0x20u, 0xE6u, 0x20u, 0x58u, 0xCFu,
      0x2Eu, 0xFFu, 0x06u, 0x99u, 0x15u, 0x2Eu, 0xA1u,
      0x9Bu, 0x15u, 0x40u, 0x2Eu, 0xA3u, 0x9Bu, 0x15u,
  };
  std::memcpy(com.data() + 0x0100u, int08_isr, sizeof(int08_isr));

  // At CS:0x0DA4 (file off 0x0CA4): jump to reload stub at CS:0x0D00 (off 0x0C00).
  com[0x0CA4u] = 0xE9u;
  com[0x0CA5u] = 0x59u;
  com[0x0CA6u] = 0xFFu;

  // Reload mock at CS:0x0D00 (file off 0x0C00):
  const std::uint8_t reload_stub[] = {
      0xFFu, 0x06u, 0x00u, 0x0Fu,        // inc word ds:[0x0F00]
      0xA1u, static_cast<std::uint8_t>(reload_flags_off & 0xFFu),
      static_cast<std::uint8_t>(reload_flags_off >> 8),
      0xA3u, 0x02u, 0x0Fu,               // mov ds:[0x0F02], ax
      0xA1u, static_cast<std::uint8_t>(next_scene_off & 0xFFu),
      static_cast<std::uint8_t>(next_scene_off >> 8),
      0xA3u, static_cast<std::uint8_t>(num_scene_off & 0xFFu),
      static_cast<std::uint8_t>(num_scene_off >> 8),
      0xC7u, 0x06u, static_cast<std::uint8_t>(reload_flags_off & 0xFFu),
      static_cast<std::uint8_t>(reload_flags_off >> 8), 0x00u, 0x00u,
      0xE9u, 0x90u, 0x00u,               // jmp 0x0DA9 (0x0D19 + 0x90 = 0x0DA9)
  };
  std::memcpy(com.data() + 0x0C00u, reload_stub, sizeof(reload_stub));

  // At CS:0x0DA9 (file off 0x0CA9): hlt then nop sled to CS:0x0E3E (off 0x0D3E).
  com[0x0CA9u] = 0xF4u;  // hlt

  if (include_sig) {
    const std::uint8_t sig_pal[22] = {
        0xA1u, 0xAEu, 0x0Du, 0x35u, 0x01u, 0x00u, 0xA3u, 0xAEu,
        0x0Du, 0x83u, 0x3Eu, 0x4Eu, 0x0Eu, 0x00u, 0x75u, 0x03u,
        0xE9u, 0x58u, 0xFFu, 0xE9u, 0x50u, 0xFFu,
    };
    const std::uint8_t sig_pals[22] = {
        0xA1u, 0xFAu, 0x0Du, 0x35u, 0x01u, 0x00u, 0xA3u, 0xFAu,
        0x0Du, 0x83u, 0x3Eu, 0x9Au, 0x0Eu, 0x00u, 0x75u, 0x03u,
        0xE9u, 0x58u, 0xFFu, 0xE9u, 0x50u, 0xFFu,
    };
    std::memcpy(com.data() + 0x0D3Eu, pals_layout ? sig_pals : sig_pal, 22u);
  } else {
    // Loop back to CS:0x0DA9 (0x0E41 - 0x0098 = 0x0DA9) without any signature.
    com[0x0D3Eu] = 0xE9u;
    com[0x0D3Fu] = 0x68u;
    com[0x0D40u] = 0xFFu;
  }
  return com;
}

}  // namespace

// ============================================================================
// 5. SdlHostTestPeer: comprehensive interactive & SDL event/render coverage
// ============================================================================
namespace pal {

struct SdlHostTestPeer {
  static void run_all() {
    // Set dummy video & audio drivers portably on main thread (POSIX + Windows)
    // before any host spawns threads, and restore afterwards.
    const char* prev_vdrv = std::getenv("SDL_VIDEODRIVER");
    const char* prev_adrv = std::getenv("SDL_AUDIODRIVER");
    const std::string saved_vdrv = prev_vdrv ? prev_vdrv : "";
    const std::string saved_adrv = prev_adrv ? prev_adrv : "";
    auto set_env_portable = [](const char* k, const char* v) {
#ifdef _WIN32
      _putenv_s(k, v ? v : "");
#else
      if (v != nullptr) setenv(k, v, 1);
      else unsetenv(k);
#endif
    };
    set_env_portable("SDL_VIDEODRIVER", "dummy");
    set_env_portable("SDL_AUDIODRIVER", "dummy");
    struct RestoreEnv {
      bool had_v; std::string v;
      bool had_a; std::string a;
      ~RestoreEnv() {
#ifdef _WIN32
        _putenv_s("SDL_VIDEODRIVER", had_v ? v.c_str() : "");
        _putenv_s("SDL_AUDIODRIVER", had_a ? a.c_str() : "");
#else
        if (had_v) setenv("SDL_VIDEODRIVER", v.c_str(), 1);
        else unsetenv("SDL_VIDEODRIVER");
        if (had_a) setenv("SDL_AUDIODRIVER", a.c_str(), 1);
        else unsetenv("SDL_AUDIODRIVER");
#endif
      }
    } restore_env{prev_vdrv != nullptr, saved_vdrv, prev_adrv != nullptr, saved_adrv};

    // 1. Static geometry helpers
    const auto c1 = SdlHost::clamp_initial_window_size(1280, 960, 0, 0, AspectMode::Crt4x3);
    EXT_EQ(c1.w, 1280);
    const auto c2 = SdlHost::clamp_initial_window_size(1280, 960, 1920, 1080, AspectMode::Crt4x3);
    EXT_EQ(c2.w, 1280);
    const auto c3 = SdlHost::clamp_initial_window_size(2560, 1920, 1366, 768, AspectMode::Crt4x3);
    EXT_TRUE(c3.w <= 1366 && c3.h <= 768);

    int sx = 0, sy = 0, wx = 0, wy = 0;
    SdlHost::map_window_to_screen(640, 480, 1280, 960, 2560, 1920, AspectMode::Crt4x3, sx, sy);
    EXT_EQ(sx, 160);
    EXT_EQ(sy, 100);
    SdlHost::map_screen_to_window(160, 100, 1280, 960, 2560, 1920, AspectMode::Crt4x3, wx, wy);
    EXT_TRUE(wx >= 638 && wx <= 642);
    SdlHost::map_window_to_screen(160, 100, 0, 0, 0, 0, AspectMode::Square16x10, sx, sy);
    SdlHost::map_screen_to_window(160, 100, 0, 0, 0, 0, AspectMode::Square16x10, wx, wy);

    ExtTempDir td("pal_sdl_peer");
    const auto gdir = td.path / "g";
    const auto sdir = td.path / "s";
    std::filesystem::create_directories(gdir);
    std::filesystem::create_directories(sdir);

    // Self-exiting synthetic COM: paints Mode 13h, waits 3 BIOS PIT ticks
    // (~165ms via INT 1Ah) so multiple interactive frames are guaranteed to
    // render & present into interactive_prof.tsv, then exits via INT 21h 4Ch!
    const std::vector<std::uint8_t> finite_com = {
        0xB8u, 0x13u, 0x00u, 0xCDu, 0x10u,        // Mode 13h
        0xB8u, 0x00u, 0xA0u, 0x8Eu, 0xC0u,        // es = A000
        0x31u, 0xFFu, 0xB0u, 0x3Cu,               // di = 0, al = 0x3C
        0xB9u, 0x00u, 0x10u, 0xF3u, 0xAAu,        // rep stosb 4096
        0xFBu,                                    // sti
        0xB4u, 0x00u, 0xCDu, 0x1Au,               // int 1Ah -> dx = start_tick
        0x89u, 0xD3u,                             // mov bx, dx
        // wait_loop:
        0xB4u, 0x00u, 0xCDu, 0x1Au,               // int 1Ah
        0x29u, 0xDAu,                             // sub dx, bx
        0x83u, 0xFAu, 0x03u,                      // cmp dx, 3
        0x72u, 0xF5u,                             // jb wait_loop (-11)
        0xB8u, 0x00u, 0x4Cu, 0xCDu, 0x21u,        // exit 0
    };
    ext_write_bytes(gdir / "FINITE.COM", finite_com);

    // 2. Direct interactive SdlHost internals via friend access
    {
      HostOptions opts;
      opts.game_dir = gdir;
      opts.save_dir = sdir;
      opts.exe_name = "FINITE.COM";
      opts.renderer = RendererPreference::Cpu;
      opts.upscale_mode = UpscaleMode::Nearest;
      opts.window_scale = 2;
      opts.threads = 2;
      opts.profile_frames_path = td.path / "peer_prof.tsv";

      SdlHost host(opts);
      EXT_TRUE(host.profiler_.open(opts.profile_frames_path));
      EXT_TRUE(host.init_sdl());
      EXT_TRUE(host.window_ != nullptr);
      EXT_TRUE(host.renderer_ != nullptr);
      EXT_TRUE(host.texture_ != nullptr);

      // Audio callback (valid, odd remainder, invalid) — lock device so
      // SDL's background audio thread cannot race on the SPSC consumer side.
      std::array<std::uint8_t, 5003> abuf{};
      if (host.audio_dev_ != 0) SDL_LockAudioDevice(host.audio_dev_);
      SdlHost::sdl_audio_callback(&host, abuf.data(), static_cast<int>(abuf.size()));
      SdlHost::sdl_audio_callback(&host, abuf.data(), 0);
      SdlHost::sdl_audio_callback(nullptr, abuf.data(), 64);
      if (host.audio_dev_ != 0) SDL_UnlockAudioDevice(host.audio_dev_);

      // Texture & renderer recreate & render reset
      EXT_TRUE(!host.recreate_frame_texture(0, 0, UpscaleMode::Nearest));
      EXT_TRUE(host.recreate_frame_texture(640, 400, UpscaleMode::Scale2x));
      EXT_TRUE(host.recreate_renderer_after_reset());
      EXT_TRUE(host.recreate_frame_texture(320, 200, UpscaleMode::Nearest));
      host.handle_render_reset(false);
      host.handle_render_reset(true);

      // Keydown / keyup: all QoL hotkeys + behavioral assertions + every XT key + WASD + repeats
      auto make_kev = [](SDL_Keycode sym, Uint16 mod = 0, Uint8 rep = 0,
                         SDL_Scancode sc = SDL_SCANCODE_UNKNOWN) {
        SDL_KeyboardEvent k{};
        k.keysym.sym = sym;
        k.keysym.mod = mod;
        k.keysym.scancode = sc;
        k.repeat = rep;
        return k;
      };
      host.handle_keydown(make_kev(SDLK_TAB));
      host.handle_keydown(make_kev(SDLK_TAB, 0, 1));
      host.handle_keyup(make_kev(SDLK_TAB));
      host.handle_keydown(make_kev(SDLK_F4));
      host.handle_keydown(make_kev(SDLK_F5));
      EXT_EQ(host.aspect_mode_, AspectMode::Crt4x3);
      host.handle_keydown(make_kev(SDLK_F7));
      EXT_EQ(host.aspect_mode_, AspectMode::Square16x10);
      host.handle_keydown(make_kev(SDLK_F7));
      EXT_EQ(host.aspect_mode_, AspectMode::Crt4x3);
      host.handle_keydown(make_kev(SDLK_F11));
      host.handle_keydown(make_kev(SDLK_RETURN, KMOD_ALT));
      host.handle_keydown(make_kev(SDLK_SPACE, 0, 1));  // Repeat ignored
      EXT_EQ(host.machine_.base_speed_multiplier(), 2);  // F4 cycled 1x -> 2x
      EXT_EQ(host.upscaler_.mode(), UpscaleMode::Sharp2x);  // F5 cycled Nearest -> Sharp2x

      const SDL_Keycode all_keys[] = {
          SDLK_ESCAPE, SDLK_1, SDLK_2, SDLK_3, SDLK_4, SDLK_5, SDLK_6, SDLK_7,
          SDLK_8, SDLK_9, SDLK_0, SDLK_MINUS, SDLK_EQUALS, SDLK_BACKSPACE,
          SDLK_q, SDLK_w, SDLK_e, SDLK_r, SDLK_t, SDLK_y, SDLK_u, SDLK_i,
          SDLK_o, SDLK_p, SDLK_LEFTBRACKET, SDLK_RIGHTBRACKET, SDLK_RETURN,
          SDLK_LCTRL, SDLK_a, SDLK_s, SDLK_d, SDLK_f, SDLK_g, SDLK_h, SDLK_j,
          SDLK_k, SDLK_l, SDLK_SEMICOLON, SDLK_QUOTE, SDLK_BACKQUOTE,
          SDLK_LSHIFT, SDLK_BACKSLASH, SDLK_z, SDLK_x, SDLK_c, SDLK_v, SDLK_b,
          SDLK_n, SDLK_m, SDLK_COMMA, SDLK_PERIOD, SDLK_SLASH, SDLK_RSHIFT,
          SDLK_LALT, SDLK_SPACE, SDLK_F1, SDLK_F2, SDLK_F3, SDLK_F6, SDLK_F8,
          SDLK_F9, SDLK_F10, SDLK_HOME, SDLK_UP, SDLK_PAGEUP, SDLK_LEFT,
          SDLK_RIGHT, SDLK_END, SDLK_DOWN, SDLK_PAGEDOWN, SDLK_PRINTSCREEN,
      };
      for (SDL_Keycode k : all_keys) {
        host.handle_keydown(make_kev(k));
        host.handle_keyup(make_kev(k));
      }
      // --wasd + modifier change between keydown and keyup must release the originally emitted XT scancode!
      host.opts_.wasd_movement = true;
      for (SDL_Keycode k : {SDLK_w, SDLK_a, SDLK_s, SDLK_d}) {
        host.handle_keydown(make_kev(k));
        host.handle_keyup(make_kev(k));
      }
      host.handle_keydown(make_kev(SDLK_w, 0, 0, SDL_SCANCODE_W));
      EXT_EQ(host.pressed_xt_scancodes_[SDL_SCANCODE_W], 0x48u);
      EXT_TRUE(host.machine_.keyboard().is_scancode_down(0x48u));
      // Release W while holding Ctrl -> must still release Up (0x48), not leave it stuck!
      host.handle_keyup(make_kev(SDLK_w, KMOD_LCTRL, 0, SDL_SCANCODE_W));
      EXT_EQ(host.pressed_xt_scancodes_[SDL_SCANCODE_W], 0u);
      EXT_TRUE(!host.machine_.keyboard().is_scancode_down(0x48u));
      host.opts_.wasd_movement = false;

      // Gamepad axes & D-Pad independence + button release on close_gamepad()
      host.set_gamepad_dir(-1, true);
      host.handle_gamepad_axis(SDL_CONTROLLER_AXIS_LEFTX, -20000);
      EXT_TRUE(host.gamepad_dirs_[2]);
      host.handle_gamepad_axis(SDL_CONTROLLER_AXIS_LEFTX, 20000);
      EXT_TRUE(host.gamepad_dirs_[3] && !host.gamepad_dirs_[2]);
      host.handle_gamepad_axis(SDL_CONTROLLER_AXIS_LEFTX, 0);
      EXT_TRUE(!host.gamepad_dirs_[3]);
      host.handle_gamepad_axis(SDL_CONTROLLER_AXIS_LEFTY, -20000);
      host.handle_gamepad_axis(SDL_CONTROLLER_AXIS_LEFTY, 20000);
      host.handle_gamepad_axis(SDL_CONTROLLER_AXIS_LEFTY, 0);
      // Hold D-Pad Left -> analog deadzone jitter must NOT cancel D-Pad Left!
      host.handle_gamepad_button(SDL_CONTROLLER_BUTTON_DPAD_LEFT, true);
      EXT_TRUE(host.gamepad_dirs_[2]);
      host.handle_gamepad_axis(SDL_CONTROLLER_AXIS_LEFTX, 0);
      EXT_TRUE(host.gamepad_dirs_[2]);
      host.handle_gamepad_button(SDL_CONTROLLER_BUTTON_DPAD_LEFT, false);
      EXT_TRUE(!host.gamepad_dirs_[2]);
      // Held button A must be released by close_gamepad()
      host.handle_gamepad_button(SDL_CONTROLLER_BUTTON_A, true);
      EXT_TRUE(host.gamepad_held_scancodes_[0x39u]);
      host.close_gamepad();
      EXT_TRUE(!host.gamepad_held_scancodes_[0x39u]);
      EXT_TRUE(!host.machine_.keyboard().is_scancode_down(0x39u));
      for (std::uint8_t btn : {
               static_cast<std::uint8_t>(SDL_CONTROLLER_BUTTON_DPAD_UP),
               static_cast<std::uint8_t>(SDL_CONTROLLER_BUTTON_DPAD_DOWN),
               static_cast<std::uint8_t>(SDL_CONTROLLER_BUTTON_DPAD_LEFT),
               static_cast<std::uint8_t>(SDL_CONTROLLER_BUTTON_DPAD_RIGHT),
               static_cast<std::uint8_t>(SDL_CONTROLLER_BUTTON_A),
               static_cast<std::uint8_t>(SDL_CONTROLLER_BUTTON_B),
               static_cast<std::uint8_t>(SDL_CONTROLLER_BUTTON_X),
               static_cast<std::uint8_t>(SDL_CONTROLLER_BUTTON_Y),
               static_cast<std::uint8_t>(SDL_CONTROLLER_BUTTON_LEFTSHOULDER),
               static_cast<std::uint8_t>(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER),
               static_cast<std::uint8_t>(SDL_CONTROLLER_BUTTON_START),
               static_cast<std::uint8_t>(SDL_CONTROLLER_BUTTON_BACK),
               static_cast<std::uint8_t>(SDL_CONTROLLER_BUTTON_GUIDE),
           }) {
        host.handle_gamepad_button(btn, true);
        host.handle_gamepad_button(btn, false);
      }

      // Host events queue (1:1 screen-space Warp 0..319 & Cursor) -> drain_host_events()
      {
        HostEvent wev;
        wev.type = HostEvent::Type::Warp;
        wev.x = 160;
        wev.y = 100;
        host.event_queue_.push(wev);
        HostEvent cev;
        cev.type = HostEvent::Type::Cursor;
        cev.shape = host.machine_.mouse().cursor_shape();
        cev.visible = true;
        host.event_queue_.push(cev);
        host.drain_host_events();
        EXT_TRUE(host.cached_cursor_visible_);
      }

      // Push synthetic SDL events and drain via process_sdl_events()
      auto push_ev = [](const SDL_Event& ev) {
        SDL_Event copy = ev;
        SDL_PushEvent(&copy);
      };
      {
        SDL_Event ev{};
        ev.type = SDL_WINDOWEVENT;
        ev.window.event = SDL_WINDOWEVENT_RESIZED;
        host.cached_cursor_scale_ = 0;
        push_ev(ev);
        ev.window.event = SDL_WINDOWEVENT_DISPLAY_CHANGED;
        push_ev(ev);
        ev.window.event = SDL_WINDOWEVENT_FOCUS_LOST;
        push_ev(ev);
#if SDL_VERSION_ATLEAST(2, 0, 9)
        ev = SDL_Event{};
        ev.type = SDL_DISPLAYEVENT;
        push_ev(ev);
#endif

        ev = SDL_Event{};
        ev.type = SDL_MOUSEMOTION;
        ev.motion.x = 320; ev.motion.y = 240;
        push_ev(ev);

        for (Uint8 b : {Uint8(SDL_BUTTON_LEFT), Uint8(SDL_BUTTON_RIGHT), Uint8(SDL_BUTTON_MIDDLE)}) {
          ev = SDL_Event{};
          ev.type = SDL_MOUSEBUTTONDOWN;
          ev.button.button = b; ev.button.x = 320; ev.button.y = 240;
          push_ev(ev);
          ev.type = SDL_MOUSEBUTTONUP;
          push_ev(ev);
        }

        ev = SDL_Event{};
        ev.type = SDL_KEYDOWN; ev.key.keysym.sym = SDLK_SPACE;
        push_ev(ev);
        ev.type = SDL_KEYUP;
        push_ev(ev);

        ev = SDL_Event{};
        ev.type = SDL_CONTROLLERAXISMOTION;
        ev.caxis.axis = SDL_CONTROLLER_AXIS_LEFTX; ev.caxis.value = 0;
        push_ev(ev);
        ev = SDL_Event{};
        ev.type = SDL_CONTROLLERBUTTONDOWN;
        ev.cbutton.button = SDL_CONTROLLER_BUTTON_A;
        push_ev(ev);
        ev.type = SDL_CONTROLLERBUTTONUP;
        push_ev(ev);

        ev = SDL_Event{};
        ev.type = SDL_CONTROLLERDEVICEADDED; push_ev(ev);
        ev.type = SDL_CONTROLLERDEVICEREMOVED; push_ev(ev);
        ev.type = SDL_RENDER_TARGETS_RESET; push_ev(ev);
        ev.type = SDL_RENDER_DEVICE_RESET; push_ev(ev);
        ev.type = SDL_AUDIODEVICEREMOVED;
        ev.adevice.iscapture = 0;
        ev.adevice.which = host.audio_dev_;
        push_ev(ev);
        ev.type = SDL_AUDIODEVICEADDED;
        ev.adevice.iscapture = 0;
        push_ev(ev);
        ev = SDL_Event{};
        ev.type = SDL_QUIT;
        push_ev(ev);

        bool running = true;
        host.process_sdl_events(running);
        EXT_TRUE(!running);
        // Verify focus-loss cleared held keyboard/gamepad state
        EXT_TRUE(!host.gamepad_dirs_[0] && !host.gamepad_dirs_[1] &&
                 !host.gamepad_dirs_[2] && !host.gamepad_dirs_[3]);
        EXT_TRUE(!host.gamepad_held_scancodes_[0x39u]);
        // Audio hotplug removed->added must re-enable audio output cleanly
        EXT_TRUE(host.machine_.audio().output_enabled() || host.audio_dev_ == 0u);
      }

      // upload_rects (empty, partial <60%, full >60%) & present_slot
      std::vector<std::uint32_t> argb(320 * 200, 0xFF445566u);
      EXT_EQ(host.upload_rects(argb.data(), {}), 0u);
      UpscaleDirtyRect part{true, false, 0, 0, 32, 32};
      EXT_EQ(host.upload_rects(argb.data(), std::span<const UpscaleDirtyRect>(&part, 1)), 1024u);
      UpscaleDirtyRect full{true, true, 0, 0, 320, 200};
      EXT_EQ(host.upload_rects(argb.data(), std::span<const UpscaleDirtyRect>(&full, 1)), 64000u);

      FrameMailbox::Slot slot;
      slot.gen = 1u;
      slot.w = 640;
      slot.h = 400;
      slot.scale = 2;
      slot.mode = UpscaleMode::Scale2x;
      slot.argb.assign(640u * 400u, 0xFF112233u);
      slot.tile_gen.fill(1u);
      slot.status.mode = UpscaleMode::Scale2x;
      slot.status.speed_multiplier = 2;
      EXT_TRUE(host.present_slot(slot));

      // present_gpu_slot & handle_render_reset under mock GlRenderer (safe under dummy
      // video driver; avoid calling SDL_GL_SwapWindow on a non-GL real desktop window)
      ExtMockGlState gst;
      g_emg = &gst;
      gpu::GlProcs procs;
      EXT_TRUE(procs.load(&ext_mock_gl_proc));
      host.gl_renderer_ = std::make_unique<gpu::GlRenderer>();
      EXT_TRUE(host.gl_renderer_->init(procs));
      host.render_backend_ = RenderBackendKind::OpenGL33;
      host.handle_render_reset(true);
      EXT_TRUE(host.recreate_renderer_after_reset());

      const char* active_vdrv = SDL_GetCurrentVideoDriver();
      const bool safe_dummy_swap =
          (active_vdrv != nullptr && std::string_view(active_vdrv) == "dummy");

      GpuFrameMailbox::Slot gslot;
      gslot.gen = 1u;
      gslot.src_w = 320;
      gslot.src_h = 200;
      gslot.out_w = 1280;
      gslot.out_h = 800;
      gslot.scale = 4;
      gslot.mode = UpscaleMode::Xbr4x;
      gslot.vram_tile_gen.fill(1u);
      gslot.palette_gen = 1u;
      gslot.glyph_gen = 1u;
      gslot.full_recompose_gen = 1u;
      gslot.status.mode = UpscaleMode::Xbr4x;
      if (safe_dummy_swap) {
        host.gpu_palette_smoother_.set_enabled(true);
        host.gpu_palette_smoother_.reset();
        host.gpu_last_slot_gen_ = 0u;
        gslot.palette_argb.fill(0xFF000000u);
        EXT_TRUE(host.present_gpu_slot(gslot));
        // Step 1 of fade-in triggers GPU palette smoother and step_gpu_palette_fade()
        gslot.gen = 2u;
        gslot.palette_gen = 2u;
        gslot.full_recompose_gen = 2u;
        gslot.palette_argb.fill(0xFF101010u);
        EXT_TRUE(host.present_gpu_slot(gslot));
        EXT_TRUE(host.gpu_palette_smoother_.is_animating());
        host.host_clock_epoch_ -= std::chrono::milliseconds(30);
        EXT_TRUE(host.step_gpu_palette_fade());
        // Advancing past fade duration finishes cleanly and uploads final palette
        host.host_clock_epoch_ -= std::chrono::milliseconds(100);
        EXT_TRUE(host.step_gpu_palette_fade());
        EXT_TRUE(!host.gpu_palette_smoother_.is_animating());
        // Deterministic post-completion call is always a no-op
        EXT_TRUE(!host.step_gpu_palette_fade());
        // Same-palette recompose_with_palette is idempotent no-op
        EXT_TRUE(!host.gl_renderer_->recompose_with_palette(gslot.palette_argb));
        // reset_tracking() invalidates Pass 1 state -> recompose_with_palette must refuse
        host.gl_renderer_->reset_tracking();
        std::array<std::uint32_t, 256> post_reset_pal{};
        post_reset_pal.fill(0xFF334455u);
        EXT_TRUE(!host.gl_renderer_->recompose_with_palette(post_reset_pal));
        host.gpu_palette_smoother_.set_enabled(false);
      } else {
        EXT_TRUE(host.gl_renderer_->upload_and_compose(gslot).ok);
        std::array<std::uint32_t, 256> pal_ov{};
        pal_ov.fill(0xFF223344u);
        EXT_TRUE(host.gl_renderer_->recompose_with_palette(pal_ov));
        EXT_TRUE(!host.gl_renderer_->recompose_with_palette(pal_ov));
        host.gl_renderer_->reset_tracking();
        pal_ov.fill(0xFF334455u);
        EXT_TRUE(!host.gl_renderer_->recompose_with_palette(pal_ov));
      }
      // Failure fallback in present_gpu_slot (returns before SDL_GL_SwapWindow)
      gst.fbo_status = 0x8CD6u;
      gslot.gen = 3u;
      gslot.out_w = 640;
      gslot.out_h = 400;
      gslot.mode = UpscaleMode::Xbr2x;
      EXT_TRUE(!host.present_gpu_slot(gslot));
      gst.fbo_status = gpu::kGlFramebufferComplete;

      // Verify configure_palette_smoothing routing matrix
      host.opts_.smooth_fade = true;
      host.opts_.deterministic = false;
      host.opts_.font_scale_mode = FontScaleMode::Unscaled;
      host.render_backend_ = RenderBackendKind::OpenGL33;
      host.configure_palette_smoothing();
      EXT_TRUE(host.gpu_palette_smoother_.enabled());
      EXT_TRUE(!host.session_.smooth_fade_enabled());

      host.opts_.font_scale_mode = FontScaleMode::Scaled;
      host.configure_palette_smoothing();
      EXT_TRUE(host.gpu_palette_smoother_.enabled());
      EXT_TRUE(!host.session_.smooth_fade_enabled());

      host.opts_.font_scale_mode = FontScaleMode::Hd4x;
      host.configure_palette_smoothing();
      EXT_TRUE(!host.gpu_palette_smoother_.enabled());
      EXT_TRUE(host.session_.smooth_fade_enabled());

      host.opts_.font_scale_mode = FontScaleMode::Unscaled;
      host.render_backend_ = RenderBackendKind::SdlRenderer;
      host.configure_palette_smoothing();
      EXT_TRUE(!host.gpu_palette_smoother_.enabled());
      EXT_TRUE(host.session_.smooth_fade_enabled());

      host.opts_.smooth_fade = false;
      host.render_backend_ = RenderBackendKind::OpenGL33;
      host.configure_palette_smoothing();
      EXT_TRUE(!host.gpu_palette_smoother_.enabled());
      EXT_TRUE(!host.session_.smooth_fade_enabled());

      host.render_backend_ = RenderBackendKind::SdlRenderer;
      host.configure_palette_smoothing();
      EXT_TRUE(!host.gpu_palette_smoother_.enabled());
      EXT_TRUE(!host.session_.smooth_fade_enabled());

      host.opts_.smooth_fade = true;
      host.opts_.deterministic = true;
      host.configure_palette_smoothing();
      EXT_TRUE(!host.gpu_palette_smoother_.enabled());
      EXT_TRUE(!host.session_.smooth_fade_enabled());
      host.opts_.deterministic = false;

      host.gl_renderer_->shutdown();
      EXT_EQ(gst.live_objects.size(), 0u);
      host.gl_renderer_.reset();
      host.render_backend_ = RenderBackendKind::SdlRenderer;
      g_emg = nullptr;
    }

    // 3. Full interactive run() end-to-end on self-exiting FINITE.COM!
    {
      HostOptions opts;
      opts.game_dir = gdir;
      opts.save_dir = sdir;
      opts.exe_name = "FINITE.COM";
      opts.renderer = RendererPreference::Cpu;
      opts.upscale_mode = UpscaleMode::Nearest;
      opts.window_scale = 2;
      opts.profile_frames_path = td.path / "interactive_prof.tsv";
      SdlHost host(opts);
      EXT_EQ(host.run(), 0);
      EXT_TRUE(std::filesystem::exists(opts.profile_frames_path));
      // Verify at least 1 interactive frame data row was actually rendered & recorded
      std::ifstream pifs(opts.profile_frames_path);
      std::string line;
      int line_count = 0;
      while (std::getline(pifs, line)) {
        if (!line.empty()) ++line_count;
      }
      EXT_TRUE(line_count >= 2);
    }

    // 4. SdlHost::run() error paths (unwritable profile path, missing EXE, bad headless cmds)
    {
      HostOptions opts;
      opts.game_dir = gdir;
      opts.save_dir = sdir;
      opts.exe_name = "FINITE.COM";
      opts.profile_frames_path = td.path / "no_such_dir" / "sub" / "p.tsv";
      opts.headless_script = "quit";
      SdlHost host(opts);
      EXT_EQ(host.run(), 1);
    }
    {
      HostOptions opts;
      opts.game_dir = gdir;
      opts.save_dir = sdir;
      opts.exe_name = "NO_SUCH.EXE";
      opts.headless_script = "quit";
      SdlHost host(opts);
      EXT_EQ(host.run(), 1);
    }
    for (const char* bad_script : {
             "frames:0",
             "wait_idle:bad",
             "wait_ms:-1",
             "key:notakey",
             "hold:up:0",
             "hold:notakey:2",
             "keydown:notakey",
             "move:1",
             "click:bad:1",
             "speed:3",
             "scale:bogus",
             "aspect",
             "aspect:9:9",
             "screenshot",
             "reset_audio_peak:extra",
             "stats:extra",
             "quit:extra",
             "unknown_cmd",
         }) {
      HostOptions opts;
      opts.game_dir = gdir;
      opts.save_dir = sdir;
      opts.exe_name = "FINITE.COM";
      opts.headless_script = bad_script;
      opts.deterministic = true;
      SdlHost host(opts);
      EXT_EQ(host.run(), 2);
    }

    // 5. Fast-Travel F8 overlay UI, pause/unpause, input suppression,
    //    OpenGL33 overlay sync, render-reset recovery, window-title no-churn,
    //    vanilla opt-in guard, and headless `warp:` against OVERW.COM.
    {
      // Vanilla run (travel disabled): F8 passes through as XT scancode 0x42
      // into guest keyboard state and never opens the overlay.
      HostOptions opts;
      opts.game_dir = gdir;
      opts.save_dir = sdir;
      opts.exe_name = "FINITE.COM";
      opts.cheats.travel = false;
      auto host = std::make_unique<SdlHost>(opts);
      EXT_TRUE(host->init_sdl());
      SDL_KeyboardEvent f8{};
      f8.keysym.sym = SDLK_F8;
      f8.keysym.scancode = SDL_SCANCODE_F8;
      host->handle_keydown(f8);
      EXT_TRUE(!host->travel_overlay_.visible());
      EXT_TRUE(!host->session_.paused());
      EXT_EQ(host->pressed_xt_scancodes_[SDL_SCANCODE_F8], 0x42u);
      EXT_TRUE(host->machine_.keyboard().is_scancode_down(0x42u));
      EXT_TRUE(host->machine_.keyboard().has_pending_scancode());
      host->handle_keyup(f8);
      EXT_EQ(host->pressed_xt_scancodes_[SDL_SCANCODE_F8], 0u);
      EXT_TRUE(!host->machine_.keyboard().is_scancode_down(0x42u));
      host->shutdown_sdl();
    }
    {
      // Opt-in travel enabled: exercise F8 open/close, held-input release,
      // strict keyboard/gamepad/mouse suppression, numpad/Alt+Tab/Super/Ctrl+U,
      // key-repeat guards, CPU & OpenGL33 overlay sync/retry/reset, and
      // window-title no-churn on tile steps.
      HostOptions opts;
      opts.game_dir = gdir;
      opts.save_dir = sdir;
      opts.exe_name = "FINITE.COM";
      opts.cheats.travel = true;
      auto host = std::make_unique<SdlHost>(opts);
      EXT_TRUE(host->init_sdl());
      EXT_TRUE(host->machine_.boot("FINITE.COM"));
      host->travel_overlay_.set_catalog(host->machine_.build_travel_catalog());

      auto send_key = [&](SDL_Keycode sym, Uint16 mod = 0, Uint8 repeat = 0) {
        SDL_KeyboardEvent ev{};
        ev.keysym.sym = sym;
        ev.keysym.mod = mod;
        ev.keysym.scancode = SDL_GetScancodeFromKey(sym);
        ev.repeat = repeat;
        host->handle_keydown(ev);
        host->handle_keyup(ev);
      };
      auto drain_guest_kbd = [&]() {
        std::uint8_t sc = 0u;
        while (host->machine_.keyboard().pop_for_irq1(sc)) {
        }
      };

      // Hold a guest key, gamepad direction, and mouse button before pressing F8:
      // opening the overlay MUST release all held guest inputs cleanly.
      SDL_KeyboardEvent up_dn{};
      up_dn.keysym.sym = SDLK_UP;
      up_dn.keysym.scancode = SDL_SCANCODE_UP;
      host->handle_keydown(up_dn);
      host->handle_gamepad_axis(SDL_CONTROLLER_AXIS_LEFTX, 30000);
      host->machine_.mouse().set_button(0, true);
      EXT_TRUE(host->machine_.keyboard().any_key_down());
      EXT_TRUE(host->gamepad_dirs_[3]);
      EXT_TRUE(host->machine_.mouse().any_button_down());

      // Open overlay with F8 -> pauses session, opens picker, releases inputs.
      send_key(SDLK_F8);
      EXT_TRUE(host->travel_overlay_.visible());
      EXT_TRUE(host->session_.paused());
      EXT_EQ(host->pressed_xt_scancodes_[SDL_SCANCODE_UP], 0u);
      EXT_TRUE(!host->gamepad_dirs_[0] && !host->gamepad_dirs_[1] &&
               !host->gamepad_dirs_[2] && !host->gamepad_dirs_[3]);
      EXT_TRUE(!host->machine_.keyboard().any_key_down());
      EXT_TRUE(!host->machine_.mouse().any_button_down());
      drain_guest_kbd();

      // Present overlay on CPU renderer (creates overlay_texture_), then
      // trigger target reset and full device reset (`recreate_renderer_after_reset`).
      host->present_texture();
      EXT_TRUE(host->overlay_texture_ != nullptr);
      EXT_TRUE(!host->travel_overlay_.dirty());
      host->handle_render_reset(false);
      EXT_TRUE(host->overlay_texture_ == nullptr);
      EXT_TRUE(host->travel_overlay_.dirty());
      host->present_texture();
      EXT_TRUE(host->overlay_texture_ != nullptr);

      host->handle_render_reset(true);
      EXT_TRUE(host->overlay_texture_ == nullptr);
      EXT_TRUE(host->travel_overlay_.dirty());
      EXT_TRUE(host->recreate_renderer_after_reset());
      EXT_TRUE(host->renderer_ != nullptr);
      EXT_TRUE(host->overlay_texture_ == nullptr);
      host->present_texture();
      EXT_TRUE(host->overlay_texture_ != nullptr);

      // Window-title no-churn: tile/scene steps with identical mode/speed/aspect
      // must update view_status_ & overlay dirty flag WITHOUT calling SDL_SetWindowTitle.
      HostStatus tstat = host->session_.status();
      tstat.mode = UpscaleMode::Sharp4x;
      tstat.speed_multiplier = 1;
      tstat.in_overworld = true;
      tstat.current_scene = 23u;
      tstat.current_tile_x = 10u;
      tstat.current_tile_y = 20u;
      host->update_window_title(tstat);
      host->present_texture();
      EXT_TRUE(!host->travel_overlay_.dirty());
      SDL_SetWindowTitle(host->window_, "PAL_NO_CHURN_SENTINEL");
      tstat.current_tile_x = 11u;
      tstat.current_tile_y = 21u;
      host->update_window_title(tstat);
      EXT_EQ(std::string_view(SDL_GetWindowTitle(host->window_)),
             "PAL_NO_CHURN_SENTINEL");
      EXT_EQ(host->view_status_.current_tile_x, 11u);
      EXT_EQ(host->view_status_.current_tile_y, 21u);
      EXT_TRUE(host->travel_overlay_.dirty());
      // Changing speed_multiplier DOES update the window title.
      tstat.speed_multiplier = 2;
      host->update_window_title(tstat);
      EXT_TRUE(std::string_view(SDL_GetWindowTitle(host->window_)).find("2x") !=
               std::string_view::npos);

      // Key repeats (`ev.repeat = 1`) on F8/Esc/Enter/Tab/F2/Ctrl+U/Ctrl+E are ignored.
      send_key(SDLK_F8, 0, 1);
      EXT_TRUE(host->travel_overlay_.visible());
      send_key(SDLK_ESCAPE, 0, 1);
      EXT_TRUE(host->travel_overlay_.visible());
      send_key(SDLK_RETURN, 0, 1);
      EXT_TRUE(host->travel_overlay_.visible());
      EXT_TRUE(!host->machine_.warp_pending());
      send_key(SDLK_TAB, 0, 1);
      EXT_EQ(host->travel_overlay_.category(), TravelCategory::All);
      send_key(SDLK_F2, 0, 1);
      EXT_TRUE(!host->travel_overlay_.run_enter_script());
      send_key(SDLK_e, KMOD_CTRL, 1);
      EXT_TRUE(!host->travel_overlay_.run_enter_script());

      // Window QoL hotkeys while overlay open: F7 toggles aspect ratio.
      const AspectMode aspect0 = host->aspect_mode_;
      send_key(SDLK_F7);
      EXT_TRUE(host->aspect_mode_ != aspect0);
      send_key(SDLK_F7);
      EXT_EQ(host->aspect_mode_, aspect0);
      send_key(SDLK_F11);

      // Overlay list navigation with real assertions.
      EXT_EQ(host->travel_overlay_.selected_index(), 0);
      send_key(SDLK_DOWN);
      EXT_EQ(host->travel_overlay_.selected_index(), 1);
      send_key(SDLK_UP);
      EXT_EQ(host->travel_overlay_.selected_index(), 0);
      send_key(SDLK_PAGEDOWN);
      EXT_TRUE(host->travel_overlay_.selected_index() > 0);
      send_key(SDLK_PAGEUP);
      EXT_EQ(host->travel_overlay_.selected_index(), 0);
      send_key(SDLK_END);
      const int last_idx =
          static_cast<int>(host->travel_overlay_.visible_entry_count()) - 1;
      EXT_EQ(host->travel_overlay_.selected_index(), last_idx);
      send_key(SDLK_HOME);
      EXT_EQ(host->travel_overlay_.selected_index(), 0);

      // Category cycling + Alt/Ctrl/Super+Tab suppression.
      send_key(SDLK_RIGHT);
      EXT_EQ(host->travel_overlay_.category(), TravelCategory::Towns);
      send_key(SDLK_LEFT);
      EXT_EQ(host->travel_overlay_.category(), TravelCategory::All);
      send_key(SDLK_TAB);
      EXT_EQ(host->travel_overlay_.category(), TravelCategory::Towns);
      send_key(SDLK_TAB, KMOD_ALT);
      send_key(SDLK_TAB, KMOD_CTRL);
      send_key(SDLK_TAB, KMOD_GUI);
      EXT_EQ(host->travel_overlay_.category(), TravelCategory::Towns);
      send_key(SDLK_TAB, KMOD_SHIFT);
      EXT_EQ(host->travel_overlay_.category(), TravelCategory::All);

      // Mode toggles: F2 and Ctrl+E.
      EXT_TRUE(!host->travel_overlay_.run_enter_script());
      send_key(SDLK_F2);
      EXT_TRUE(host->travel_overlay_.run_enter_script());
      send_key(SDLK_e, KMOD_CTRL);
      EXT_TRUE(!host->travel_overlay_.run_enter_script());

      // Printable typing + numpad digits + punctuation + modifier suppression + Ctrl+U.
      send_key(SDLK_s);
      send_key(SDLK_u);
      send_key(SDLK_1);
      send_key(SDLK_KP_0);
      send_key(SDLK_KP_1);
      send_key(SDLK_KP_9);
      send_key(SDLK_MINUS);
      send_key(SDLK_MINUS, KMOD_SHIFT);
      send_key(SDLK_UNDERSCORE);
      send_key(SDLK_COLON);
      send_key(SDLK_SEMICOLON, KMOD_SHIFT);
      send_key(SDLK_COMMA);
      send_key(SDLK_SPACE);
      // Ignored modifier/special combinations must NOT mutate filter_text().
      send_key(SDLK_1, KMOD_SHIFT);   // Shift-digit suppressed
      send_key(SDLK_a, KMOD_GUI);     // Super+a suppressed
      send_key(SDLK_a, KMOD_ALT);     // Alt+a suppressed
      send_key(SDLK_KP_5, KMOD_CTRL); // Ctrl+KP_5 suppressed
      send_key(SDLK_KP_5, KMOD_ALT);  // Alt+KP_5 suppressed
      send_key(SDLK_KP_5, KMOD_GUI);  // Super+KP_5 suppressed
      send_key(SDLK_F1);              // Unmapped key ignored
      EXT_EQ(host->travel_overlay_.filter_text(), "su1019-__::, ");
      // Repeat Ctrl+U and Alt/Gui+Ctrl+U do not clear; clean Ctrl+U clears filter!
      send_key(SDLK_u, KMOD_CTRL, 1);
      send_key(SDLK_u, KMOD_CTRL | KMOD_ALT);
      send_key(SDLK_u, KMOD_CTRL | KMOD_GUI);
      EXT_EQ(host->travel_overlay_.filter_text(), "su1019-__::, ");
      send_key(SDLK_BACKSPACE);
      EXT_EQ(host->travel_overlay_.filter_text(), "su1019-__::,");
      send_key(SDLK_u, KMOD_CTRL);
      EXT_TRUE(host->travel_overlay_.filter_text().empty());

      // Strict guest keyboard suppression: zero scancodes leaked while overlay open!
      EXT_TRUE(!host->machine_.keyboard().has_pending_scancode());
      EXT_TRUE(!host->machine_.keyboard().any_key_down());

      // Gamepad axis suppression & overlay gamepad button routing with assertions.
      host->handle_gamepad_axis(SDL_CONTROLLER_AXIS_LEFTX, 30000);
      host->handle_gamepad_axis(SDL_CONTROLLER_AXIS_LEFTY, -30000);
      EXT_TRUE(!host->gamepad_dirs_[0] && !host->gamepad_dirs_[1] &&
               !host->gamepad_dirs_[2] && !host->gamepad_dirs_[3]);
      host->handle_gamepad_button(SDL_CONTROLLER_BUTTON_DPAD_DOWN, false);
      EXT_EQ(host->travel_overlay_.selected_index(), 0);
      host->handle_gamepad_button(SDL_CONTROLLER_BUTTON_DPAD_DOWN, true);
      EXT_EQ(host->travel_overlay_.selected_index(), 1);
      host->handle_gamepad_button(SDL_CONTROLLER_BUTTON_DPAD_UP, true);
      EXT_EQ(host->travel_overlay_.selected_index(), 0);
      host->handle_gamepad_button(SDL_CONTROLLER_BUTTON_DPAD_RIGHT, true);
      EXT_EQ(host->travel_overlay_.category(), TravelCategory::Towns);
      host->handle_gamepad_button(SDL_CONTROLLER_BUTTON_DPAD_LEFT, true);
      EXT_EQ(host->travel_overlay_.category(), TravelCategory::All);
      host->handle_gamepad_button(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, true);
      EXT_EQ(host->travel_overlay_.category(), TravelCategory::Towns);
      host->handle_gamepad_button(SDL_CONTROLLER_BUTTON_LEFTSHOULDER, true);
      EXT_EQ(host->travel_overlay_.category(), TravelCategory::All);
      host->handle_gamepad_button(SDL_CONTROLLER_BUTTON_Y, true);
      EXT_TRUE(host->travel_overlay_.run_enter_script());
      host->handle_gamepad_button(SDL_CONTROLLER_BUTTON_Y, true);
      EXT_TRUE(!host->travel_overlay_.run_enter_script());
      EXT_TRUE(!host->machine_.keyboard().has_pending_scancode());

      // Mouse motion + click suppression while overlay is open.
      const int mx0 = host->machine_.mouse().x();
      const int my0 = host->machine_.mouse().y();
      SDL_Event mev{};
      mev.type = SDL_MOUSEMOTION;
      mev.motion.x = 120;
      mev.motion.y = 80;
      SDL_PushEvent(&mev);
      SDL_Event bdn{};
      bdn.type = SDL_MOUSEBUTTONDOWN;
      bdn.button.button = SDL_BUTTON_LEFT;
      bdn.button.x = 120;
      bdn.button.y = 80;
      SDL_PushEvent(&bdn);
      bool running = true;
      host->process_sdl_events(running);
      EXT_EQ(host->machine_.mouse().x(), mx0);
      EXT_EQ(host->machine_.mouse().y(), my0);
      EXT_TRUE(!host->machine_.mouse().any_button_down());

      // Gamepad B closes overlay and unpauses.
      host->handle_gamepad_button(SDL_CONTROLLER_BUTTON_B, true);
      EXT_TRUE(!host->travel_overlay_.visible());
      EXT_TRUE(!host->session_.paused());

      // Re-open with F8 and close via F8 toggle.
      send_key(SDLK_F8);
      EXT_TRUE(host->travel_overlay_.visible());
      send_key(SDLK_F8);
      EXT_TRUE(!host->travel_overlay_.visible());

      // Re-open with F8 and confirm destination with SDLK_KP_ENTER -> queues warp.
      send_key(SDLK_F8);
      EXT_TRUE(host->travel_overlay_.visible());
      send_key(SDLK_KP_ENTER);
      EXT_TRUE(!host->travel_overlay_.visible());
      EXT_TRUE(!host->session_.paused());
      EXT_TRUE(host->machine_.warp_pending());

      // Reboot to clear pending warp, then confirm via Gamepad A with real assertions.
      EXT_TRUE(host->machine_.dos().mcb_free(host->machine_.dos().root_psp()));
      EXT_TRUE(host->machine_.boot("FINITE.COM"));
      EXT_TRUE(!host->machine_.warp_pending());
      send_key(SDLK_F8);
      EXT_TRUE(host->travel_overlay_.visible());
      EXT_TRUE(host->session_.paused());
      host->handle_gamepad_button(SDL_CONTROLLER_BUTTON_A, true);
      EXT_TRUE(!host->travel_overlay_.visible());
      EXT_TRUE(!host->session_.paused());
      EXT_TRUE(host->machine_.warp_pending());

      // Re-open and close via Escape.
      send_key(SDLK_F8);
      EXT_TRUE(host->travel_overlay_.visible());
      send_key(SDLK_ESCAPE);
      EXT_TRUE(!host->travel_overlay_.visible());
      EXT_TRUE(!host->session_.paused());

      // OpenGL33 overlay sync, failed-upload dirty retry, present_gpu_texture(),
      // handle_render_reset(true), and close_travel_overlay() GL hide.
      {
        ExtMockGlState gst{};
        g_emg = &gst;
        gpu::GlProcs procs{};
        EXT_TRUE(procs.load(&ext_mock_gl_proc));
        host->gl_renderer_ = std::make_unique<gpu::GlRenderer>();
        EXT_TRUE(host->gl_renderer_->init(procs));
        host->render_backend_ = RenderBackendKind::OpenGL33;

        // Closed overlay -> sync sets GL overlay_visible false.
        host->gl_renderer_->set_overlay_visible(true);
        host->sync_travel_overlay_texture();
        EXT_TRUE(!host->gl_renderer_->overlay_visible());

        // Open overlay + inject upload failure -> marks dirty for retry & stays hidden.
        send_key(SDLK_F8);
        EXT_TRUE(host->travel_overlay_.visible());
        gst.fail_tex_err = 0x0505u;
        host->sync_travel_overlay_texture();
        EXT_TRUE(!host->gl_renderer_->overlay_visible());
        EXT_TRUE(host->travel_overlay_.dirty());
        gst.fail_tex_err = 0u;

        // Retry succeeds -> GL overlay visible and clean.
        host->sync_travel_overlay_texture();
        EXT_TRUE(host->gl_renderer_->overlay_visible());
        EXT_TRUE(!host->travel_overlay_.dirty());

        // Device reset under OpenGL33 marks overlay dirty; present_gpu_texture()
        // re-syncs and draws overlay.
        host->handle_render_reset(true);
        EXT_TRUE(host->travel_overlay_.dirty());
        const char* vdrv = SDL_GetCurrentVideoDriver();
        const bool safe_swap =
            (vdrv != nullptr && std::string_view(vdrv) == "dummy");
        if (safe_swap) {
          const int draws0 = gst.draw_calls;
          host->present_gpu_texture();
          EXT_TRUE(!host->travel_overlay_.dirty());
          EXT_TRUE(host->gl_renderer_->overlay_visible());
          EXT_EQ(gst.draw_calls, draws0 + 1);
          EXT_EQ(gst.last_draw_overlay_active, 2);
        } else {
          host->sync_travel_overlay_texture();
          EXT_TRUE(!host->travel_overlay_.dirty());
        }

        // close_travel_overlay() immediately hides GL overlay.
        host->close_travel_overlay(/*unpause=*/true);
        EXT_TRUE(!host->travel_overlay_.visible());
        EXT_TRUE(!host->gl_renderer_->overlay_visible());
        EXT_TRUE(!host->session_.paused());

        host->gl_renderer_->shutdown();
        EXT_TRUE(gst.live_objects.empty());
        host->gl_renderer_.reset();
        host->render_backend_ = RenderBackendKind::SdlRenderer;
        g_emg = nullptr;
      }

      host->shutdown_sdl();
      EXT_TRUE(!host->title_initialized_);
    }

    // Interactive render-reset while paused with Fast-Travel overlay open MUST
    // re-present `mailbox_.current_acquired()` first (preserving frozen game
    // frame instead of leaving `uploaded_gen() == 0`).
    const auto ow_gdir = td.path / "ow_game";
    const auto ow_sdir = td.path / "ow_save";
    std::filesystem::create_directories(ow_gdir);
    std::filesystem::create_directories(ow_sdir);
    ext_write_bytes(ow_gdir / "OVERW.COM",
                    ext_build_synth_overworld_com(/*pals_layout=*/false));
    ext_write_bytes(ow_gdir / "SSS.MKF", ext_build_synth_sss_mkf());
    {
      std::vector<std::uint8_t> day_night_pal(1536u, 0x32u);
      std::fill(day_night_pal.begin() + 768, day_night_pal.end(), 0x14u);
      ext_write_bytes(ow_gdir / "PAT.MKF", ext_make_mkf({day_night_pal}));
    }
    {
      HostOptions opts;
      opts.game_dir = ow_gdir;
      opts.save_dir = ow_sdir;
      opts.exe_name = "OVERW.COM";
      opts.renderer = RendererPreference::Cpu;
      opts.upscale_mode = UpscaleMode::Nearest;
      opts.cheats.travel = true;
      auto host = std::make_unique<SdlHost>(opts);
      EXT_TRUE(host->init_sdl());
      EXT_TRUE(host->machine_.boot("OVERW.COM"));
      host->travel_overlay_.set_catalog(host->machine_.travel_catalog());

      std::thread driver([&]() {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (host->machine_.audio().total_rendered_frames() < 3000u &&
               std::chrono::steady_clock::now() < deadline) {
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));

        SDL_Event f8_dn{};
        f8_dn.type = SDL_KEYDOWN;
        f8_dn.key.keysym.sym = SDLK_F8;
        f8_dn.key.keysym.scancode = SDL_SCANCODE_F8;
        SDL_PushEvent(&f8_dn);
        SDL_Event f8_up = f8_dn;
        f8_up.type = SDL_KEYUP;
        SDL_PushEvent(&f8_up);

        // Wait until audio frame counter stops advancing (EmuThread is paused).
        std::uint64_t prev_af = host->machine_.audio().total_rendered_frames();
        int stable = 0;
        while (stable < 2 && std::chrono::steady_clock::now() < deadline) {
          std::this_thread::sleep_for(std::chrono::milliseconds(15));
          const std::uint64_t cur_af =
              host->machine_.audio().total_rendered_frames();
          if (cur_af == prev_af) {
            ++stable;
          } else {
            prev_af = cur_af;
            stable = 0;
          }
        }

        // Trigger render-target reset while paused + overlay open.
        SDL_Event rst{};
        rst.type = SDL_RENDER_TARGETS_RESET;
        SDL_PushEvent(&rst);
        std::this_thread::sleep_for(std::chrono::milliseconds(60));

        SDL_Event q{};
        q.type = SDL_QUIT;
        SDL_PushEvent(&q);
      });

      EXT_EQ(host->run_interactive(), 0);
      driver.join();
      EXT_TRUE(host->travel_overlay_.visible());
      EXT_TRUE(host->session_.paused());
      EXT_TRUE(host->mailbox_.current_acquired() != nullptr);
      if (host->mailbox_.current_acquired() != nullptr) {
        EXT_EQ(host->present_.uploaded_gen(),
               host->mailbox_.current_acquired()->gen);
        EXT_TRUE(host->present_.uploaded_gen() > 0u);
      }
      EXT_TRUE(host->overlay_texture_ != nullptr);
      host->shutdown_sdl();
    }

    // Headless `warp:` end-to-end against OVERW.COM + synthetic SSS.MKF:
    // verifies actual warp completion, `:enter` propagation, and `stats` telemetry.
    {
      std::ostringstream cap_out;
      struct CoutGuard {
        std::streambuf* prev;
        ~CoutGuard() { std::cout.rdbuf(prev); }
      } guard{std::cout.rdbuf(cap_out.rdbuf())};

      HostOptions opts;
      opts.game_dir = ow_gdir;
      opts.save_dir = ow_sdir;
      opts.exe_name = "OVERW.COM";
      opts.cheats.travel = true;
      opts.headless_script = "frames:4;warp:suzhou:20,30:enter;stats;quit";
      opts.deterministic = true;
      auto host = std::make_unique<SdlHost>(opts);
      EXT_EQ(host->run(), 0);
      EXT_TRUE(host->machine_.pal_overworld_hooked());
      EXT_EQ(host->machine_.warp_completed_gen(), 1u);
      EXT_EQ(host->machine_.current_scene(), 23u);
      EXT_EQ(host->machine_.current_tile_x(), 20u);
      EXT_EQ(host->machine_.current_tile_y(), 30u);
      EXT_EQ(util::read_le16(host->machine_.guest_ram() + 0x30000u + 0x0F02u),
             0x000Du);
      const std::string stats_out = cap_out.str();
      EXT_TRUE(stats_out.find("[pal-stats]") != std::string::npos);
      EXT_TRUE(stats_out.find("scene=23") != std::string::npos);
      EXT_TRUE(stats_out.find("tile=20,30") != std::string::npos);
      EXT_TRUE(stats_out.find("warps=1") != std::string::npos);
    }

    // Headless `warp:` error paths (unplayable scene 20, malformed colon
    // segments, trailing comma, disabled travel, out-of-range scene ID).
    for (const auto& [travel_on, script, expected_rc] :
         std::vector<std::tuple<bool, const char*, int>>{
             {true, "warp", 2},
             {true, "warp:", 2},
             {false, "warp:suzhou", 2},
             {true, "warp:999", 2},
             {true, "warp:20", 2},
             {true, "warp:suzhou:", 2},
             {true, "warp:suzhou::30,50", 2},
             {true, ":warp:suzhou", 2},
             {true, "warp:suzhou:10,20,", 2},
             {true, "warp:suzhou:10,20:enter:", 2},
         }) {
      HostOptions opts;
      opts.game_dir = ow_gdir;
      opts.save_dir = ow_sdir;
      opts.exe_name = "OVERW.COM";
      opts.cheats.travel = travel_on;
      opts.headless_script = script;
      opts.deterministic = true;
      auto host = std::make_unique<SdlHost>(opts);
      EXT_EQ(host->run(), expected_rc);
    }
  }
};

}  // namespace pal

void test_idle_yielding_and_smooth_fade() {
  using namespace pal;
  // 1. Audio I/O activity, Keyboard8042 any_key_down, MouseHle any_button_down
  {
    MixedAudio audio;
    EXT_EQ(audio.consume_io_activity(), 0u);
    audio.port_out8(0x0388u, 0x01u);
    audio.port_out8(0x0389u, 0x20u);
    audio.port_out8(0x0388u, 0x02u, /*count_activity=*/false);
    EXT_EQ(audio.consume_io_activity(), 2u);
    EXT_EQ(audio.consume_io_activity(), 0u);

    Keyboard8042 kbd;
    EXT_TRUE(!kbd.any_key_down());
    kbd.push_scancode(0x39u, true);
    EXT_TRUE(kbd.any_key_down());
    kbd.push_scancode(0x39u, true);  // duplicate press keeps count accurate
    EXT_TRUE(kbd.any_key_down());
    kbd.push_scancode(0x39u, false);
    EXT_TRUE(!kbd.any_key_down());
    kbd.push_scancode(0x48u, true);
    kbd.push_scancode(0x50u, true);
    kbd.release_all_keys();
    EXT_TRUE(!kbd.any_key_down());
    kbd.push_scancode(0x1Cu, true);
    kbd.reset();
    EXT_TRUE(!kbd.any_key_down());

    MouseHle mouse;
    EXT_TRUE(!mouse.any_button_down());
    mouse.set_button(0, true);
    EXT_TRUE(mouse.any_button_down());
    mouse.set_button(0, false);
    // Physical button release clears any_button_down() immediately even before
    // INT 33h AX=0003h drains latched_buttons_ (PAL!.EXE never calls INT 33h).
    EXT_TRUE(!mouse.any_button_down());
    mouse.reset();
    EXT_TRUE(!mouse.any_button_down());
  }

  // 2. PAL-aware timer spin-loop yielding (`PAL_Delay` & `PAL_WaitFrame`),
  //    direct keyboard-poll yielding (`PAL_UpdateKeyState` INT 0xF9),
  //    IRQ stale-yield clearing, audio EOI isolation, and 60 Hz intro-skip pacing.
  {
    ExtTempDir td("pal_cov_idle_");
    const auto gdir = td.path / "game";
    const auto sdir = td.path / "saves";
    std::filesystem::create_directories(gdir);
    std::filesystem::create_directories(sdir);

    // Tiny .COM that simply spins forever after we relocate PC to our test stubs.
    const std::vector<std::uint8_t> com = {0xEB, 0xFE};
    ext_write_bytes(gdir / "IDLE.COM", com);

    MachineConfig cfg;
    cfg.game_dir = gdir;
    cfg.save_dir = sdir;
    cfg.exe_name = "IDLE.COM";
    X86Machine m(cfg);
    EXT_TRUE(m.boot("IDLE.COM"));

    // Place synthetic INT 08h tick handler + PAL_Delay + PAL_WaitFrame in seg 0x3000.
    constexpr std::uint16_t kTimerSeg = 0x3000u;
    const std::uint32_t tbase = static_cast<std::uint32_t>(kTimerSeg) << 4;
    // INT 08h ISR at 3000:14A3 containing verified 14-byte kPalTickSig + EOI + IRET.
    constexpr std::uint8_t kIsr08[] = {
        0x50u,  // push ax
        0x2Eu, 0xFFu, 0x06u, 0x99u, 0x15u,  // inc word ptr cs:[1599h]
        0x2Eu, 0xA1u, 0x9Bu, 0x15u,         // mov ax, cs:[159Bh]
        0x40u,                              // inc ax
        0x2Eu, 0xA3u, 0x9Bu, 0x15u,         // mov cs:[159Bh], ax
        0xB0u, 0x20u, 0xE6u, 0x20u,         // mov al, 0x20; out 0x20, al
        0x58u, 0xCFu,                       // pop ax; iret
    };
    std::memcpy(m.guest_ram() + tbase + 0x14A3u, kIsr08, sizeof(kIsr08));
    // Secondary INT 08h ISR at 3000:14D0 that writes OPL2 port 0x0388 while pic_isr_ != 0
    constexpr std::uint8_t kIsr08Audio[] = {
        0x50u, 0x52u,                       // push ax; push dx
        0x2Eu, 0xFFu, 0x06u, 0x99u, 0x15u,  // inc word ptr cs:[1599h]
        0xBAu, 0x88u, 0x03u, 0xB0u, 0x01u, 0xEEu,  // mov dx, 0x388; mov al, 1; out dx, al
        0xB0u, 0x20u, 0xE6u, 0x20u,         // mov al, 0x20; out 0x20, al
        0x5Au, 0x58u, 0xCFu,                // pop dx; pop ax; iret
    };
    std::memcpy(m.guest_ram() + tbase + 0x14D0u, kIsr08Audio, sizeof(kIsr08Audio));
    // Tertiary INT 08h ISR at 3000:1500 calling PAL_UpdateKeyState (3100:01A4) 3x
    // with IF=1 while pic_isr_==0x01 (must NOT yield!), writing sentinel 0x42 to 3200:0010.
    constexpr std::uint8_t kIsr08KeyPoll[] = {
        0xFBu, 0x50u, 0x51u, 0x06u,         // sti; push ax; push cx; push es
        0xB9u, 0x03u, 0x00u,                // mov cx, 3
        0x51u,                              // push cx
        0xB8u, 0x00u, 0x32u, 0x50u,         // mov ax, 0x3200; push ax
        0x33u, 0xC0u, 0x50u,                // xor ax, ax; push ax
        0x9Au, 0xA4u, 0x01u, 0x00u, 0x31u,  // call far 3100:01A4
        0x59u,                              // pop cx
        0xE2u, 0xF0u,                       // loop 0x1507
        0xB8u, 0x00u, 0x32u, 0x8Eu, 0xC0u,  // mov ax, 0x3200; mov es, ax
        0x26u, 0xC6u, 0x06u, 0x10u, 0x00u, 0x42u,  // mov byte ptr es:[0010h], 0x42
        0xB0u, 0x20u, 0xE6u, 0x20u,         // EOI
        0x07u, 0x59u, 0x58u, 0xCFu,         // pop es; pop cx; pop ax; iret
    };
    std::memcpy(m.guest_ram() + tbase + 0x1500u, kIsr08KeyPoll, sizeof(kIsr08KeyPoll));
    // PAL_Delay spin at 3000:1417: cmp ax, cs:[1599h]; jg -7; jmp $
    constexpr std::uint8_t kDelaySpin[] = {
        0x2Eu, 0x3Bu, 0x06u, 0x99u, 0x15u, 0x7Fu, 0xF9u, 0xEBu, 0xFEu,
    };
    std::memcpy(m.guest_ram() + tbase + 0x1417u, kDelaySpin, sizeof(kDelaySpin));
    // PAL_WaitFrame spin at 3000:1438: cmp cx, cs:[1599h]; ja -7; jmp $
    constexpr std::uint8_t kWaitSpin[] = {
        0x2Eu, 0x3Bu, 0x0Eu, 0x99u, 0x15u, 0x77u, 0xF9u, 0xEBu, 0xFEu,
    };
    std::memcpy(m.guest_ram() + tbase + 0x1438u, kWaitSpin, sizeof(kWaitSpin));
    auto set_ivt08 = [&](std::uint16_t seg, std::uint16_t off) {
      m.guest_ram()[0x08u * 4u + 0u] = static_cast<std::uint8_t>(off & 0xFFu);
      m.guest_ram()[0x08u * 4u + 1u] = static_cast<std::uint8_t>(off >> 8);
      m.guest_ram()[0x08u * 4u + 2u] = static_cast<std::uint8_t>(seg & 0xFFu);
      m.guest_ram()[0x08u * 4u + 3u] = static_cast<std::uint8_t>(seg >> 8);
    };
    set_ivt08(kTimerSeg, 0x14A3u);

    // Place synthetic INT 09h + PAL_UpdateKeyState (with non-0xA4 offset to
    // verify wildcarded signature matching!) in seg 0x3100.
    constexpr std::uint16_t kKeySeg = 0x3100u;
    const std::uint32_t kbase = static_cast<std::uint32_t>(kKeySeg) << 4;
    // Minimal INT 09h ISR at 3100:006E: push ax; in al, 0x60; mov al, 0x20; out 0x20, al; pop ax; iret
    constexpr std::uint8_t kIsr09[] = {
        0x50u, 0xE4u, 0x60u, 0xB0u, 0x20u, 0xE6u, 0x20u, 0x58u, 0xCFu,
    };
    std::memcpy(m.guest_ram() + kbase + 0x006Eu, kIsr09, sizeof(kIsr09));
    // PAL_UpdateKeyState at 3100:01A4 (uses 0x00B8 wildcard offset) -> clean retf 4
    constexpr std::uint8_t kKeyPollFn[] = {
        0x55u, 0x8Bu, 0xECu, 0x1Eu, 0x06u, 0x56u, 0x57u, 0xFCu,
        0xC4u, 0x7Eu, 0x06u, 0x0Eu, 0x1Fu, 0xBEu, 0xB8u, 0x00u,
        0xA5u, 0xB9u, 0x6Cu, 0x00u, 0xFAu, 0xADu, 0x26u, 0x8Bu,
        0x15u, 0x0Au, 0xC0u, 0xFBu, 0x5Fu, 0x5Eu, 0x07u, 0x1Fu,
        0x5Du, 0xCAu, 0x04u, 0x00u,
    };
    std::memcpy(m.guest_ram() + kbase + 0x01A4u, kKeyPollFn, sizeof(kKeyPollFn));
    // Caller loop at 3100:0300: push 0x3200; push 0x0000; push cs; call 0x01A4; jmp 0x0300
    constexpr std::uint8_t kKeyLoop[] = {
        0xB8u, 0x00u, 0x32u, 0x50u,  // mov ax, 0x3200; push ax
        0x33u, 0xC0u, 0x50u,         // xor ax, ax; push ax
        0x0Eu,                       // push cs
        0xE8u, 0x99u, 0xFEu,         // call 0x01A4
        0xEBu, 0xF3u,                // jmp 0x0300
    };
    std::memcpy(m.guest_ram() + kbase + 0x0300u, kKeyLoop, sizeof(kKeyLoop));
    // CLI-guarded caller loop at 3100:0320 (IF == 0 on INT 0xF9 -> must NOT yield)
    constexpr std::uint8_t kKeyLoopCli[] = {
        0xFAu,                       // cli
        0xB8u, 0x00u, 0x32u, 0x50u,  // mov ax, 0x3200; push ax
        0x33u, 0xC0u, 0x50u,         // xor ax, ax; push ax
        0x0Eu,                       // push cs
        0xE8u, 0x78u, 0xFEu,         // call 0x01A4
        0xEBu, 0xF2u,                // jmp 0x0320
    };
    std::memcpy(m.guest_ram() + kbase + 0x0320u, kKeyLoopCli, sizeof(kKeyLoopCli));
    // Mainline OPL2 audio-active caller loop at 3100:0340 (must survive INT 08h EOI)
    constexpr std::uint8_t kKeyLoopAudio[] = {
        0xBAu, 0x88u, 0x03u, 0xB0u, 0x01u, 0xEEu,  // mov dx, 0x388; mov al, 1; out dx, al
        0xB8u, 0x00u, 0x32u, 0x50u,                // mov ax, 0x3200; push ax
        0x33u, 0xC0u, 0x50u,                       // xor ax, ax; push ax
        0x0Eu,                                     // push cs
        0xE8u, 0x53u, 0xFEu,                       // call 0x01A4
        0xEBu, 0xEDu,                              // jmp 0x0340
    };
    std::memcpy(m.guest_ram() + kbase + 0x0340u, kKeyLoopAudio, sizeof(kKeyLoopAudio));
    // 2-IRQ wake-to-VRAM-work loop at 3100:0700 (disjoint from 3000:1400..159C):
    // polls INT 0xF9 until [3000:1599] >= 2, then fills 10000 bytes (40k instrs
    // > 6 slices) at 0xA000:0000 with 0x5A, then jmp $.
    constexpr std::uint8_t kWakeWorkLoop[] = {
        0xB8u, 0x00u, 0x32u, 0x50u,                 // mov ax, 0x3200; push ax
        0x33u, 0xC0u, 0x50u,                        // xor ax, ax; push ax
        0x0Eu,                                      // push cs
        0xE8u, 0x99u, 0xFAu,                        // call 0x01A4 (01A4 - 070B = FA99)
        0xB8u, 0x00u, 0x30u, 0x8Eu, 0xC0u,          // mov ax, 0x3000; mov es, ax
        0x26u, 0x83u, 0x3Eu, 0x99u, 0x15u, 0x02u,   // cmp word ptr es:[1599h], 2
        0x72u, 0xE8u,                               // jb 0x0700
        0xB8u, 0x00u, 0xA0u, 0x8Eu, 0xC0u,          // mov ax, 0xA000; mov es, ax
        0x33u, 0xFFu,                               // xor di, di
        0xB9u, 0x10u, 0x27u,                        // mov cx, 10000
        0xB0u, 0x5Au,                               // mov al, 0x5A
        0x26u, 0x88u, 0x05u,                        // mov es:[di], al
        0x47u, 0x49u, 0x75u, 0xF9u,                 // inc di; dec cx; jnz 0x0724
        0xEBu, 0xFEu,                               // jmp $
    };
    std::memcpy(m.guest_ram() + kbase + 0x0700u, kWakeWorkLoop, sizeof(kWakeWorkLoop));
    // Point IVT[09h] to 3100:006E.
    m.guest_ram()[0x09u * 4u + 0u] = 0x6Eu;
    m.guest_ram()[0x09u * 4u + 1u] = 0x00u;
    m.guest_ram()[0x09u * 4u + 2u] = 0x00u;
    m.guest_ram()[0x09u * 4u + 3u] = 0x31u;

    // Trigger Mode 13h hook discovery via 1 short frame.
    m.video().reset_mode(0x13u, true);
    m.run_frame(0.001, 0.001);
    EXT_TRUE(m.pal_hooks_installed());
    EXT_TRUE(m.pal_idle_hooks_installed());
    EXT_EQ(m.guest_ram()[kbase + 0x01A4u], 0xCDu);
    EXT_EQ(m.guest_ram()[kbase + 0x01A5u], 0xF9u);

    auto write_tick_a = [&](std::uint16_t v) {
      m.guest_ram()[tbase + 0x1599u] = static_cast<std::uint8_t>(v & 0xFFu);
      m.guest_ram()[tbase + 0x159Au] = static_cast<std::uint8_t>(v >> 8);
    };

    // 2a. PAL_Delay spin (`AX > tick_a`): yields `Idle` with `!is_waiting_for_input()`
    write_tick_a(0u);
    x86emu_set_seg_register(m.emu(), m.emu()->x86.R_CS_SEL, kTimerSeg);
    m.emu()->x86.R_EIP = 0x1417u;
    m.emu()->x86.R_AX = 10u;
    m.emu()->x86.R_EFLG = F_ALWAYS_ON | FB_IF;
    m.run_frame(0.001, 0.012);
    EXT_EQ(m.last_frame_stats().yield_reason, GuestYieldReason::Idle);
    EXT_TRUE(!m.is_waiting_for_input());
    EXT_TRUE(m.last_frame_stats().guest_instrs <= 12000u);

    // PAL_Delay signed wraparound: tick_a = -1 (0xFFFF), AX = +1 -> still waiting (Idle)
    write_tick_a(0xFFFFu);
    m.emu()->x86.R_EIP = 0x1417u;
    m.emu()->x86.R_AX = 0x0001u;
    m.run_frame(0.001, 0.012);
    EXT_EQ(m.last_frame_stats().yield_reason, GuestYieldReason::Idle);
    EXT_TRUE(!m.is_waiting_for_input());

    // PAL_Delay signed boundary: tick_a = +32767 (0x7FFF), AX = -32768 (0x8000) -> exits!
    write_tick_a(0x7FFFu);
    m.emu()->x86.R_EIP = 0x1417u;
    m.emu()->x86.R_AX = 0x8000u;
    m.run_frame(0.001, 0.002);
    EXT_EQ(m.last_frame_stats().yield_reason, GuestYieldReason::Budget);
    EXT_EQ(m.emu()->x86.R_IP, 0x141Eu);

    // Segment-aliasing guard (`R_CS != pal_tick_seg_`): same linear PC 0x31417 via 3100:0417
    m.guest_ram()[kbase + 0x1599u] = 0u;
    m.guest_ram()[kbase + 0x159Au] = 0u;
    x86emu_set_seg_register(m.emu(), m.emu()->x86.R_CS_SEL, kKeySeg);
    m.emu()->x86.R_EIP = 0x0417u;
    m.emu()->x86.R_AX = 10u;
    m.emu()->x86.R_EFLG = F_ALWAYS_ON | FB_IF;
    m.run_frame(0.001, 0.002);
    EXT_EQ(m.last_frame_stats().yield_reason, GuestYieldReason::Budget);

    // 2b. PAL_Delay exiting (`AX <= tick_a`): does NOT falsely yield!
    write_tick_a(0u);
    x86emu_set_seg_register(m.emu(), m.emu()->x86.R_CS_SEL, kTimerSeg);
    m.emu()->x86.R_AX = 0u;
    m.emu()->x86.R_EIP = 0x1417u;
    m.run_frame(0.001, 0.002);
    EXT_EQ(m.last_frame_stats().yield_reason, GuestYieldReason::Budget);
    EXT_EQ(m.emu()->x86.R_IP, 0x141Eu);  // exited cmp/jg onto `jmp $`

    // 2c. PAL_WaitFrame spin (`CX > tick_a` unsigned): yields `Idle` with `!is_waiting_for_input()`,
    //     handles 16-bit unsigned wraparound & exit, and runs full budget under `--deterministic`.
    write_tick_a(0u);
    x86emu_set_seg_register(m.emu(), m.emu()->x86.R_CS_SEL, kTimerSeg);
    m.emu()->x86.R_EIP = 0x1438u;
    m.emu()->x86.R_CX = 5u;
    m.emu()->x86.R_EFLG = F_ALWAYS_ON | FB_IF;
    m.run_frame(0.001, 0.012);
    EXT_EQ(m.last_frame_stats().yield_reason, GuestYieldReason::Idle);
    EXT_TRUE(!m.is_waiting_for_input());
    EXT_TRUE(m.last_frame_stats().guest_instrs <= 12000u);

    // Unsigned boundary: tick_a = 0x7FFF, CX = 0x8000 -> `ja` loops -> Idle
    write_tick_a(0x7FFFu);
    m.emu()->x86.R_EIP = 0x1438u;
    m.emu()->x86.R_CX = 0x8000u;
    m.run_frame(0.001, 0.012);
    EXT_EQ(m.last_frame_stats().yield_reason, GuestYieldReason::Idle);
    EXT_TRUE(!m.is_waiting_for_input());

    // Unsigned wraparound: tick_a = 0xFFFF, CX = 0x0001 -> `ja` exits -> Budget
    write_tick_a(0xFFFFu);
    m.emu()->x86.R_EIP = 0x1438u;
    m.emu()->x86.R_CX = 0x0001u;
    m.run_frame(0.001, 0.002);
    EXT_EQ(m.last_frame_stats().yield_reason, GuestYieldReason::Budget);
    EXT_EQ(m.emu()->x86.R_IP, 0x143Fu);

    // Equal exit: tick_a = 5, CX = 5 -> `ja` exits -> Budget
    write_tick_a(5u);
    m.emu()->x86.R_EIP = 0x1438u;
    m.emu()->x86.R_CX = 5u;
    m.run_frame(0.001, 0.002);
    EXT_EQ(m.last_frame_stats().yield_reason, GuestYieldReason::Budget);
    EXT_EQ(m.emu()->x86.R_IP, 0x143Fu);

    // Deterministic bypass on PAL_WaitFrame
    write_tick_a(0u);
    m.emu()->x86.R_EIP = 0x1438u;
    m.emu()->x86.R_CX = 5u;
    m.set_deterministic(true);
    m.run_frame(0.001, 0.002);
    EXT_EQ(m.last_frame_stats().yield_reason, GuestYieldReason::Budget);
    m.set_deterministic(false);

    // 2d. PAL_UpdateKeyState (`INT 0xF9`) quiescent loop yields cleanly with
    //     `is_waiting_for_input()`, respects key/mouse/IF/pic_isr/activity/deterministic guards.
    x86emu_set_seg_register(m.emu(), m.emu()->x86.R_CS_SEL, kKeySeg);
    m.emu()->x86.R_EIP = 0x0300u;
    m.emu()->x86.R_EFLG = F_ALWAYS_ON | FB_IF;
    m.run_frame(0.001, 0.012);
    EXT_EQ(m.last_frame_stats().yield_reason, GuestYieldReason::Idle);
    EXT_TRUE(m.is_waiting_for_input());
    EXT_TRUE(m.last_frame_stats().guest_instrs <= 18000u);

    // Deterministic bypass on INT 0xF9
    m.set_deterministic(true);
    m.run_frame(0.001, 0.002);
    EXT_EQ(m.last_frame_stats().yield_reason, GuestYieldReason::Budget);
    EXT_TRUE(!m.is_waiting_for_input());
    m.set_deterministic(false);

    // Held key suppresses yield
    m.inject_key_scancode(0x48u, true);
    m.run_frame(0.001, 0.002);
    EXT_EQ(m.last_frame_stats().yield_reason, GuestYieldReason::Budget);
    m.release_all_keys();
    // Drain the key-up scancode via 1 short frame before testing mouse
    m.run_frame(0.001, 0.002);

    // Held mouse button suppresses yield; click+release resumes idle yielding
    // immediately while INT 33h AX=0003h still observes the latched click!
    m.mouse().set_button(0, true);
    m.run_frame(0.001, 0.002);
    EXT_EQ(m.last_frame_stats().yield_reason, GuestYieldReason::Budget);
    m.mouse().set_button(0, false);
    EXT_TRUE(!m.mouse().any_button_down());
    m.run_frame(0.001, 0.012);
    EXT_EQ(m.last_frame_stats().yield_reason, GuestYieldReason::Idle);
    EXT_TRUE(m.is_waiting_for_input());
    {
      bool was_poll = false;
      m.emu()->x86.R_AX = 0x0003u;
      m.mouse().handle_int33(m.emu(), was_poll);
      EXT_TRUE((m.emu()->x86.R_BX & 1u) != 0u);  // latched click preserved for INT 33h
      m.emu()->x86.R_AX = 0x0003u;
      m.mouse().handle_int33(m.emu(), was_poll);
      EXT_TRUE((m.emu()->x86.R_BX & 1u) != 0u);  // 2-poll latch still visible on poll #2
      m.emu()->x86.R_AX = 0x0003u;
      m.mouse().handle_int33(m.emu(), was_poll);
      EXT_EQ(m.emu()->x86.R_BX, 0u);  // drained after 2 polls
    }
    m.mouse().reset();

    // IF == 0 (CLI) suppresses INT 0xF9 yield
    x86emu_set_seg_register(m.emu(), m.emu()->x86.R_CS_SEL, kKeySeg);
    m.emu()->x86.R_EIP = 0x0320u;
    m.emu()->x86.R_EFLG = F_ALWAYS_ON | FB_IF;
    m.run_frame(0.001, 0.002);
    EXT_EQ(m.last_frame_stats().yield_reason, GuestYieldReason::Budget);
    EXT_TRUE(!m.is_waiting_for_input());

    // Program PIT ch0 to ~100 Hz (divisor 11932 -> 10 ms period) via guest port I/O
    {
      constexpr std::uint8_t kSetPit100Hz[] = {
          0xB0u, 0x36u, 0xE6u, 0x43u,  // mov al, 0x36; out 0x43, al
          0xB0u, 0x9Cu, 0xE6u, 0x40u,  // mov al, 0x9C; out 0x40, al
          0xB0u, 0x2Eu, 0xE6u, 0x40u,  // mov al, 0x2E; out 0x40, al
      };
      std::memcpy(m.guest_ram() + kbase + 0x0380u, kSetPit100Hz,
                  sizeof(kSetPit100Hz));
      x86emu_set_seg_register(m.emu(), m.emu()->x86.R_CS_SEL, kKeySeg);
      m.emu()->x86.R_EIP = 0x0380u;
      m.emu()->x86.R_EFLG = F_ALWAYS_ON | FB_IF;
      m.step_instructions(6u);
    }

    // pic_isr_ != 0 suppresses INT 0xF9 yield even when ISR re-enables IF
    m.guest_ram()[(0x3200u << 4) + 0x0010u] = 0u;
    set_ivt08(kTimerSeg, 0x1500u);
    x86emu_set_seg_register(m.emu(), m.emu()->x86.R_CS_SEL, kTimerSeg);
    m.emu()->x86.R_EIP = 0x141Eu;  // `jmp $`
    m.emu()->x86.R_EFLG = F_ALWAYS_ON | FB_IF;
    m.run_frame(0.015, 0.005);
    EXT_EQ(m.guest_ram()[(0x3200u << 4) + 0x0010u], 0x42u);
    EXT_EQ(m.last_frame_stats().yield_reason, GuestYieldReason::Budget);
    EXT_TRUE(!m.is_waiting_for_input());

    // Audio I/O inside INT 08h ISR (`pic_isr_ != 0`) is ignored -> quiescent loop yields!
    set_ivt08(kTimerSeg, 0x14D0u);
    x86emu_set_seg_register(m.emu(), m.emu()->x86.R_CS_SEL, kKeySeg);
    m.emu()->x86.R_EIP = 0x0300u;
    m.emu()->x86.R_EFLG = F_ALWAYS_ON | FB_IF;
    m.run_frame(0.015, 0.012);
    EXT_EQ(m.last_frame_stats().yield_reason, GuestYieldReason::Idle);
    EXT_TRUE(m.is_waiting_for_input());

    // Mainline audio I/O survives INT 08h EOI and resets consecutive_idle_polls_!
    x86emu_set_seg_register(m.emu(), m.emu()->x86.R_CS_SEL, kKeySeg);
    m.emu()->x86.R_EIP = 0x0340u;
    m.emu()->x86.R_EFLG = F_ALWAYS_ON | FB_IF;
    m.run_frame(0.015, 0.002);
    EXT_EQ(m.last_frame_stats().yield_reason, GuestYieldReason::Budget);
    EXT_TRUE(!m.is_waiting_for_input());

    // 2e. 2-IRQ-in-one-frame wake-to-VRAM-work: stale yield_burst_now_ cleared on IRQ #2!
    set_ivt08(kTimerSeg, 0x14A3u);
    write_tick_a(0u);
    m.video().reset_mode(0x13u, true);
    x86emu_set_seg_register(m.emu(), m.emu()->x86.R_CS_SEL, kKeySeg);
    m.emu()->x86.R_EIP = 0x0700u;
    m.emu()->x86.R_EFLG = F_ALWAYS_ON | FB_IF;
    m.run_frame(0.025, 0.050);
    EXT_EQ(m.video().latched_vram()[0], 0x5Au);
    EXT_EQ(m.video().latched_vram()[9999], 0x5Au);
    EXT_EQ(m.emu()->x86.R_IP, 0x072Bu);

    // 2f. Interactive 500 Hz `--skip-intro` (`dt_sec = 0.002`): 60 Hz time-pacing
    //     keeps boost active past 460 frames (0.92s) and completes after ~7.5s.
    {
      MachineConfig scfg;
      scfg.game_dir = gdir;
      scfg.save_dir = sdir;
      scfg.exe_name = "IDLE.COM";
      scfg.skip_intro = true;
      X86Machine sm(scfg);
      EXT_TRUE(sm.boot("IDLE.COM"));
      std::memcpy(sm.guest_ram() + tbase + 0x14A3u, kIsr08, sizeof(kIsr08));
      sm.guest_ram()[0x08u * 4u + 0u] = 0xA3u;
      sm.guest_ram()[0x08u * 4u + 1u] = 0x14u;
      sm.guest_ram()[0x08u * 4u + 2u] = 0x00u;
      sm.guest_ram()[0x08u * 4u + 3u] = 0x30u;
      sm.video().reset_mode(0x13u, true);
      sm.run_frame(0.001, 0.0005);
      EXT_TRUE(sm.pal_hooks_installed());

      for (int i = 0; i < 460; ++i) {
        sm.run_frame(0.002, 0.0002);
      }
      EXT_EQ(sm.effective_speed_multiplier(), 16);
      EXT_TRUE(sm.keyboard().has_pending_scancode() || sm.irq1_count() > 0u);

      for (int i = 0; i < 420; ++i) {
        sm.run_frame(1.0 / 60.0, 0.0002);
      }
      EXT_EQ(sm.effective_speed_multiplier(), 1);
    }
  }

  // 3. PaletteSmoother unit tests (24-bit fade, C0 handoff, adaptive EMA,
  //    2x/4x speed cadence normalization, idle & mid-fade water cycling,
  //    snap/water/flash isolation, NaN/Inf/backward guards, disable/reset)
  {
    auto make_solid_pal = [](std::uint8_t r, std::uint8_t g, std::uint8_t b) {
      PaletteSmoother::Palette p{};
      const std::uint32_t c =
          0xFF000000u | (static_cast<std::uint32_t>(r) << 16) |
          (static_cast<std::uint32_t>(g) << 8) | b;
      p.fill(c);
      return p;
    };

    PaletteSmoother sm;
    PaletteSmoother::Palette out{};
    EXT_TRUE(!sm.initialized());
    EXT_TRUE(!sm.sample(0.0, out));

    // First frame always snaps immediately.
    const auto black = make_solid_pal(0, 0, 0);
    sm.on_guest_frame(black, 1u, 260, 0.0, 1);
    EXT_TRUE(sm.initialized());
    EXT_TRUE(!sm.is_animating());
    EXT_TRUE(sm.sample(0.0, out));
    EXT_EQ(out[0], 0xFF000000u);

    // Step 1 of fade-in from black (0 -> 16): smooth 24-bit interpolation!
    const auto step1 = make_solid_pal(16, 8, 24);
    sm.on_guest_frame(step1, 2u, 0, 0.050, 1);
    EXT_TRUE(sm.is_animating());
    // Halfway through 55 ms step -> intermediate 24-bit RGB (~8, 4, 12)
    EXT_TRUE(sm.sample(0.050 + 0.0275, out));
    const std::uint8_t mid_r = static_cast<std::uint8_t>((out[0] >> 16) & 0xFFu);
    EXT_TRUE(mid_r >= 7u && mid_r <= 9u);

    // Step 2 arrives at dt=0.040s: C0 handoff from current mid-point & EMA update!
    const auto step2 = make_solid_pal(32, 16, 48);
    sm.on_guest_frame(step2, 3u, 0, 0.090, 1);
    EXT_TRUE(sm.is_animating());
    EXT_TRUE(sm.step_cadence_sec() < PaletteSmoother::kDefaultStepSec);
    // Sampling immediately at start time keeps continuous value (no backward pop)
    PaletteSmoother::Palette cont{};
    sm.sample(0.090, cont);
    EXT_TRUE(((cont[0] >> 16) & 0xFFu) >= mid_r);

    // Finish step 2 cleanly
    EXT_TRUE(sm.sample(0.250, out));
    EXT_TRUE(!sm.is_animating());
    EXT_EQ(out[0], step2[0]);

    // Idle gap > 0.25s resets cadence EMA back to default on next fade
    const auto step3 = make_solid_pal(48, 24, 72);
    sm.on_guest_frame(step3, 4u, 0, 1.000, 1);
    EXT_TRUE(sm.is_animating());
    EXT_TRUE(std::abs(sm.step_cadence_sec() - PaletteSmoother::kDefaultStepSec) <
             1e-6);

    // Mid-fade water/sparkle cycling (indices >= 0xF0 only): snaps [0xF0..0xFF]
    // immediately while preserving the in-flight [0x00..0xEF] fade!
    auto water_mid = step3;
    for (int i = 0xF0; i <= 0xFE; ++i) {
      water_mid[static_cast<std::size_t>(i)] = 0xFF204080u;
    }
    sm.on_guest_frame(water_mid, 5u, 0, 1.025, 1);
    EXT_TRUE(sm.is_animating());
    sm.sample(1.025, out);
    EXT_EQ(out[0xF0], 0xFF204080u);
    const std::uint8_t mid_step3_r =
        static_cast<std::uint8_t>((out[0] >> 16) & 0xFFu);
    EXT_TRUE(mid_step3_r > 32u && mid_step3_r < 48u);

    // Finish step 3, then idle water cycling snaps cleanly without animating
    sm.sample(1.100, out);
    EXT_TRUE(!sm.is_animating());
    EXT_EQ(out[0], step3[0]);
    auto water_idle = water_mid;
    for (int i = 0xF0; i <= 0xFE; ++i) {
      water_idle[static_cast<std::size_t>(i)] = 0xFF284890u;
    }
    sm.on_guest_frame(water_idle, 6u, 0, 1.120, 1);
    EXT_TRUE(!sm.is_animating());
    sm.sample(1.120, out);
    EXT_EQ(out[0xF0], 0xFF284890u);

    // Instant white flash (max_channel_delta > 64): snaps immediately!
    const auto white = make_solid_pal(255, 255, 255);
    sm.on_guest_frame(white, 7u, 0, 1.160, 1);
    EXT_TRUE(!sm.is_animating());
    sm.sample(1.160, out);
    EXT_EQ(out[0], 0xFFFFFFFFu);

    // Fade-out toward black followed by full-screen VRAM scene cut while black:
    // snaps immediately to black so the new scene never flashes!
    const auto dim = make_solid_pal(20, 20, 20);
    sm.on_guest_frame(dim, 8u, 0, 2.000, 1);  // big jump -> snap to dim
    sm.on_guest_frame(black, 9u, 0, 2.050, 1);  // small step -> animates to black
    EXT_TRUE(sm.is_animating());
    sm.on_guest_frame(black, 9u, 200, 2.060, 1);  // full-screen VRAM blit while black!
    EXT_TRUE(!sm.is_animating());
    sm.sample(2.060, out);
    EXT_EQ(out[0], 0xFF000000u);

    // 16x Turbo snaps immediately!
    sm.on_guest_frame(step1, 10u, 0, 2.100, 16);
    EXT_TRUE(!sm.is_animating());

    // Hard VRAM cut after idle with moderate delta (> 24) snaps immediately!
    const auto cut_pal = make_solid_pal(48, 48, 48);
    sm.on_guest_frame(cut_pal, 11u, 220, 3.000, 1);
    EXT_TRUE(!sm.is_animating());

    // Snap/water isolation: 10 Hz water cycling on overworld must NOT keep
    // `recently_fading` true and must NOT prevent a subsequent hard VRAM cut!
    auto ow_water = cut_pal;
    for (int step = 0; step < 3; ++step) {
      ow_water[0xF0] = 0xFF102030u + static_cast<std::uint32_t>(step * 0x040404u);
      sm.on_guest_frame(ow_water, static_cast<std::uint64_t>(12 + step), 0,
                        4.000 + step * 0.100, 1);
      EXT_TRUE(!sm.is_animating());
    }
    const auto next_scene = make_solid_pal(88, 88, 88);  // delta 40 in (24, 64]
    sm.on_guest_frame(next_scene, 15u, 200, 4.250, 1);
    EXT_TRUE(!sm.is_animating());  // hard cut snaps!

    // 2x / 4x speed cadence normalization (avoids double-division by speed!)
    {
      PaletteSmoother spd;
      const auto p0 = make_solid_pal(0, 0, 0);
      const auto p1 = make_solid_pal(16, 16, 16);
      const auto p2 = make_solid_pal(32, 32, 32);
      const auto p3 = make_solid_pal(48, 48, 48);
      spd.on_guest_frame(p0, 1u, 260, 0.0, 2);
      spd.on_guest_frame(p1, 2u, 0, 0.050, 2);
      // 50 ms real step at 2x == 100 ms 1x cadence -> EMA must rise above 55 ms!
      spd.on_guest_frame(p2, 3u, 0, 0.100, 2);
      EXT_TRUE(spd.step_cadence_sec() > PaletteSmoother::kDefaultStepSec);
      spd.on_guest_frame(p3, 4u, 0, 0.150, 2);
      PaletteSmoother::Palette sout{};
      spd.sample(0.150 + 0.025, sout);
      EXT_TRUE(spd.is_animating());  // not prematurely finished at 25 ms!

      // 4x speed: 13.75 ms real step == 55 ms 1x-normalized (>= kMinMeasuredStepSec)
      PaletteSmoother spd4;
      spd4.on_guest_frame(p0, 1u, 260, 0.0, 4);
      spd4.on_guest_frame(p1, 2u, 0, 0.01375, 4);
      spd4.on_guest_frame(p2, 3u, 0, 0.02750, 4);
      EXT_TRUE(std::abs(spd4.step_cadence_sec() -
                        PaletteSmoother::kDefaultStepSec) < 1e-4);
      spd4.sample(0.02750 + 0.008, sout);
      EXT_TRUE(spd4.is_animating());  // duration clamped >= kMinDurationSec (16 ms)
    }

    // NaN / +/-Inf / backward now_sec guards
    {
      const double qnan = std::numeric_limits<double>::quiet_NaN();
      const double pinf = std::numeric_limits<double>::infinity();
      const double ninf = -std::numeric_limits<double>::infinity();
      PaletteSmoother guard;
      PaletteSmoother::Palette gout{};
      guard.on_guest_frame(black, 1u, 260, qnan, 1);  // frame 0 NaN snaps safely
      EXT_TRUE(guard.initialized());
      EXT_TRUE(!guard.is_animating());
      guard.on_guest_frame(step1, 2u, 0, 1.000, 1);
      EXT_TRUE(guard.is_animating());
      guard.sample(1.030, gout);
      const std::uint32_t at_30ms = gout[0];
      // Non-finite and backward timestamps must never regress or corrupt state
      EXT_TRUE(!guard.sample(qnan, gout));
      EXT_EQ(gout[0], at_30ms);
      EXT_TRUE(!guard.sample(pinf, gout));
      EXT_EQ(gout[0], at_30ms);
      EXT_TRUE(!guard.sample(ninf, gout));
      EXT_EQ(gout[0], at_30ms);
      EXT_TRUE(!guard.sample(1.005, gout));  // backward time clamped monotonically
      EXT_EQ(gout[0], at_30ms);
      // Non-finite on_guest_frame snaps cleanly to target
      guard.on_guest_frame(step2, 3u, 0, qnan, 1);
      EXT_TRUE(!guard.is_animating());
      guard.sample(2.000, gout);
      EXT_EQ(gout[0], step2[0]);
    }

    // Disabling mid-fade snaps to target cleanly; reset clears initialized.
    const auto next_pal = make_solid_pal(104, 104, 104);
    sm.on_guest_frame(next_pal, 16u, 0, 5.050, 1);
    EXT_TRUE(sm.is_animating());
    sm.set_enabled(false);
    EXT_TRUE(!sm.is_animating());
    sm.sample(5.050, out);
    EXT_EQ(out[0], next_pal[0]);
    sm.set_enabled(false);  // idempotent
    sm.set_enabled(true);
    sm.reset();
    EXT_TRUE(!sm.initialized());
  }

  // 4. VgaMode13Video display-palette override + reset_mode + EmuSession GPU/Hd4x integration
  {
    VgaMode13Video vid;
    vid.reset_mode(0x13u, true);
    vid.port_out8(0x03C8u, 1u);
    vid.port_out8(0x03C9u, 20u);
    vid.port_out8(0x03C9u, 30u);
    vid.port_out8(0x03C9u, 40u);
    vid.vram_write8(0u, 1u);
    vid.latch_frame();
    EXT_TRUE(vid.last_latched_vram_dirty_tiles() >= 1);
    const std::uint32_t hw_col = vid.latched_palette_argb()[1];
    EXT_EQ(vid.display_palette_argb()[1], hw_col);

    auto ov = vid.latched_palette_argb();
    ov[1] = 0xFF123456u;
    EXT_TRUE(vid.set_display_palette_override(ov));
    EXT_TRUE(!vid.set_display_palette_override(ov));  // idempotent
    EXT_TRUE(vid.has_display_palette_override());
    EXT_EQ(vid.display_palette_argb()[1], 0xFF123456u);
    // Hardware 6-bit DAC readback remains completely untouched!
    vid.port_out8(0x03C7u, 1u);
    EXT_EQ(vid.port_in8(0x03C9u), 20u);
    EXT_EQ(vid.port_in8(0x03C9u), 30u);
    EXT_EQ(vid.port_in8(0x03C9u), 40u);

    // Upscaler reads display_palette_argb()
    PixelUpscaler up(1);
    up.set_mode(UpscaleMode::Nearest);
    up.upscale_from_video(vid, nullptr, true);
    EXT_EQ(up.output_argb()[0], 0xFF123456u);

    // reset_mode() while override is active clears override and bumps
    // display_palette_generation() immediately before latch_frame()!
    const std::uint32_t gen_before_reset = vid.display_palette_generation();
    vid.reset_mode(0x13u, true);
    EXT_TRUE(!vid.has_display_palette_override());
    EXT_EQ(vid.display_palette_argb()[1], hw_col);
    EXT_TRUE(vid.display_palette_generation() != gen_before_reset);

    // Also test explicit clear_display_palette_override() idempotency
    vid.latch_frame();
    ov = vid.latched_palette_argb();
    ov[1] = 0xFF654321u;
    EXT_TRUE(vid.set_display_palette_override(ov));
    EXT_TRUE(vid.clear_display_palette_override());
    EXT_TRUE(!vid.clear_display_palette_override());

    // EmuSession smooth fade integration (GPU mailbox + Hd4x font path)
    MachineConfig mcfg;
    mcfg.font_scale_mode = FontScaleMode::Hd4x;
    X86Machine m(mcfg);
    PixelUpscaler up2(1);
    EmuSession sess(m, up2);
    GpuFrameMailbox gpu_mb;
    EXT_TRUE(!sess.smooth_fade_enabled());
    sess.set_smooth_fade(true);
    EXT_TRUE(sess.smooth_fade_enabled());

    // Draw a synthetic 15x15 glyph at (0, 0) using color index 1 into VRAM + GlyphLayer4x
    std::array<std::uint8_t, 30> glyph_bits{};
    glyph_bits.fill(0xFFu);
    for (int gy = 0; gy < 15; ++gy) {
      for (int gx = 0; gx < 15; ++gx) {
        m.video().vram_write8(
            static_cast<std::uint32_t>(gy * VgaMode13Video::kWidth + gx), 1u);
      }
    }
    m.glyph_layer().on_big5_glyph_15x15(0, 0, glyph_bits, 1u, false, 0u,
                                        0xA000u, m.video());

    // Frame 0: black palette
    m.video().port_out8(0x03C8u, 0u);
    for (int i = 0; i < 256 * 3; ++i) {
      m.video().port_out8(0x03C9u, 0u);
    }
    sess.run_guest_frame(1.0 / 60.0, 0.001, nullptr);
    EXT_TRUE(m.glyph_layer().has_hd_overlay());

    // Frame 1: step DAC up to 8 (8-bit ~32) -> EmuSession activates display override
    m.video().port_out8(0x03C8u, 0u);
    for (int i = 0; i < 256 * 3; ++i) {
      m.video().port_out8(0x03C9u, 8u);
    }
    sess.run_guest_frame(1.0 / 60.0, 0.001, nullptr);
    EXT_TRUE(m.video().has_display_palette_override());
    // Non-finite dt_sec must not poison smooth_clock_sec_
    sess.run_guest_frame(std::numeric_limits<double>::quiet_NaN(), 0.001, nullptr);
    EXT_TRUE(m.video().has_display_palette_override());
    // Step 1/60s mid-fade and publish via produce_gpu_frame()
    sess.run_guest_frame(1.0 / 60.0, 0.001, nullptr);
    EXT_TRUE(m.video().has_display_palette_override());
    const std::uint32_t mid_pal1 = m.video().display_palette_argb()[1];
    EXT_TRUE(((mid_pal1 >> 16) & 0xFFu) > 0u && ((mid_pal1 >> 16) & 0xFFu) < 32u);
    bool force_full = true;
    sess.produce_gpu_frame(force_full, gpu_mb, nullptr);
    const auto* gslot_mid = gpu_mb.acquire();
    EXT_TRUE(gslot_mid != nullptr);
    EXT_EQ(gslot_mid->palette_argb[1], mid_pal1);
    EXT_TRUE(gslot_mid->text_active);

    // Advance 60 Hz frames until fade completes: override clears immediately on completion!
    for (int f = 0; f < 4; ++f) {
      sess.run_guest_frame(1.0 / 60.0, 0.001, nullptr);
    }
    EXT_TRUE(!m.video().has_display_palette_override());
    sess.produce_gpu_frame(force_full, gpu_mb, nullptr);
    const auto* gslot_end = gpu_mb.acquire();
    EXT_TRUE(gslot_end != nullptr);
    EXT_EQ(gslot_end->palette_argb[1], m.video().latched_palette_argb()[1]);

    // Mid-fade set_smooth_fade(false) clears override AND resyncs Hd4x glyphs immediately!
    m.video().port_out8(0x03C8u, 0u);
    for (int i = 0; i < 256 * 3; ++i) {
      m.video().port_out8(0x03C9u, 16u);
    }
    sess.run_guest_frame(1.0 / 60.0, 0.001, nullptr);
    EXT_TRUE(m.video().has_display_palette_override());
    const std::uint64_t glyph_gen_before = m.glyph_layer().generation();
    sess.set_smooth_fade(false);
    EXT_TRUE(!sess.smooth_fade_enabled());
    EXT_TRUE(!m.video().has_display_palette_override());
    EXT_TRUE(m.glyph_layer().generation() > glyph_gen_before);
  }

  // 5. CLI `--smooth-fade` / `--no-smooth-fade` parsing
  {
    ParsedRuntimeCli parsed;
    std::ostringstream out, err;
    EXT_EQ(parse_runtime_cli({"pal-linux"}, "pal-linux", parsed, out, err), 0);
    EXT_TRUE(parsed.opts.smooth_fade);

    EXT_EQ(parse_runtime_cli({"pal-linux", "--no-smooth-fade"}, "pal-linux",
                             parsed, out, err),
           0);
    EXT_TRUE(!parsed.opts.smooth_fade);

    EXT_EQ(parse_runtime_cli({"pal-linux", "--no-smooth-fade", "--smooth-fade"},
                             "pal-linux", parsed, out, err),
           0);
    EXT_TRUE(parsed.opts.smooth_fade);
  }
}

namespace {

struct Sf2PresetDef {
  std::string_view name;
  std::uint16_t preset = 0u;
  std::uint16_t bank = 0u;
  std::uint16_t inst_idx = 0u;
};

struct Sf2GenDef {
  std::uint16_t oper = 0u;
  std::uint16_t amount = 0u;
};

struct Sf2BuildOpts {
  std::vector<Sf2PresetDef> presets = {
      {"Sine", 0u, 0u, 0u},
      {"Drums", 0u, 128u, 0u},
  };
  std::vector<Sf2GenDef> inst_gens = {
      {38u, static_cast<std::uint16_t>(static_cast<std::int16_t>(-1200))},
      {54u, 1u},
      {53u, 0u},
  };
  bool odd_inam_pad = false;
  bool oggs_magic_in_smpl = false;
  bool omit_eop = false;
  bool omit_eoi = false;
  bool omit_eos = false;
  bool non_monotonic_pbag = false;
  bool oob_pbag_gen = false;
  std::uint32_t shdr_start = 0u;
  std::uint32_t shdr_end = 100u;
  std::uint32_t shdr_loop_s = 0u;
  std::uint32_t shdr_loop_e = 100u;
  std::uint8_t shdr_orig_pitch = 60u;
  std::uint16_t shdr_sample_type = 1u;
};

std::vector<std::uint8_t> build_custom_test_sf2(const Sf2BuildOpts& opts) {
  auto append_bytes = [](std::vector<std::uint8_t>& dst,
                         const std::vector<std::uint8_t>& src) {
    dst.insert(dst.end(), src.begin(), src.end());
  };
  auto append_fourcc = [](std::vector<std::uint8_t>& dst, const char id[5]) {
    dst.insert(dst.end(), reinterpret_cast<const std::uint8_t*>(id),
               reinterpret_cast<const std::uint8_t*>(id) + 4);
  };
  auto append_u16 = [](std::vector<std::uint8_t>& dst, std::uint16_t v) {
    dst.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    dst.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
  };
  auto append_u32 = [&](std::vector<std::uint8_t>& dst, std::uint32_t v) {
    append_u16(dst, static_cast<std::uint16_t>(v & 0xFFFFu));
    append_u16(dst, static_cast<std::uint16_t>((v >> 16) & 0xFFFFu));
  };
  auto append_str20 = [](std::vector<std::uint8_t>& dst, std::string_view s) {
    std::array<std::uint8_t, 20> buf{};
    const std::size_t n = std::min<std::size_t>(s.size(), 19u);
    std::memcpy(buf.data(), s.data(), n);
    dst.insert(dst.end(), buf.begin(), buf.end());
  };
  auto append_chunk = [&](std::vector<std::uint8_t>& dst, const char id[5],
                          const std::vector<std::uint8_t>& body) {
    append_fourcc(dst, id);
    append_u32(dst, static_cast<std::uint32_t>(body.size()));
    append_bytes(dst, body);
    if ((body.size() & 1u) != 0u) {
      dst.push_back(0u);
    }
  };
  auto append_list = [&](std::vector<std::uint8_t>& dst, const char list_id[5],
                         const std::vector<std::uint8_t>& body) {
    append_fourcc(dst, "LIST");
    append_u32(dst, static_cast<std::uint32_t>(4u + body.size()));
    append_fourcc(dst, list_id);
    append_bytes(dst, body);
    if ((body.size() & 1u) != 0u) {
      dst.push_back(0u);
    }
  };

  std::vector<std::uint8_t> info_body;
  {
    std::vector<std::uint8_t> ifil;
    append_u16(ifil, 2u);
    append_u16(ifil, 1u);
    append_chunk(info_body, "ifil", ifil);
    const std::string inam_s =
        opts.odd_inam_pad ? std::string("Odd\0\0", 5)
                          : std::string("OpenPalTest\0", 12);
    append_chunk(info_body, "INAM",
                 std::vector<std::uint8_t>(inam_s.begin(), inam_s.end()));
  }

  std::vector<std::uint8_t> sdta_body;
  {
    std::vector<std::uint8_t> smpl;
    for (int i = 0; i < 100; ++i) {
      const double rad = 2.0 * 3.14159265358979323846 *
                         static_cast<double>(i) / 100.0;
      const auto s =
          static_cast<std::int16_t>(std::lrint(24000.0 * std::sin(rad)));
      append_u16(smpl, static_cast<std::uint16_t>(s));
    }
    for (int i = 0; i < 46; ++i) {
      append_u16(smpl, 0u);
    }
    if (opts.oggs_magic_in_smpl && smpl.size() >= 4u) {
      smpl[0] = 'O';
      smpl[1] = 'g';
      smpl[2] = 'g';
      smpl[3] = 'S';
    }
    append_chunk(sdta_body, "smpl", smpl);
  }

  std::vector<std::uint8_t> pdta_body;
  {
    std::vector<std::uint8_t> phdr;
    auto add_phdr = [&](std::string_view name, std::uint16_t preset,
                        std::uint16_t bank, std::uint16_t bag_idx) {
      append_str20(phdr, name);
      append_u16(phdr, preset);
      append_u16(phdr, bank);
      append_u16(phdr, bag_idx);
      append_u32(phdr, 0u);
      append_u32(phdr, 0u);
      append_u32(phdr, 0u);
    };
    for (std::size_t i = 0; i < opts.presets.size(); ++i) {
      const auto bag_i = opts.non_monotonic_pbag
                             ? static_cast<std::uint16_t>(opts.presets.size() - i)
                             : static_cast<std::uint16_t>(i);
      add_phdr(opts.presets[i].name, opts.presets[i].preset,
               opts.presets[i].bank, bag_i);
    }
    if (!opts.omit_eop) {
      add_phdr("EOP", 0u, 0u, static_cast<std::uint16_t>(opts.presets.size()));
    }
    append_chunk(pdta_body, "phdr", phdr);

    std::vector<std::uint8_t> pbag;
    for (std::size_t i = 0; i <= opts.presets.size(); ++i) {
      const std::uint16_t gen_idx =
          (opts.oob_pbag_gen && i == opts.presets.size())
              ? 999u
              : static_cast<std::uint16_t>(i);
      append_u16(pbag, gen_idx);
      append_u16(pbag, 0u);
    }
    append_chunk(pdta_body, "pbag", pbag);

    append_chunk(pdta_body, "pmod", std::vector<std::uint8_t>(10u, 0u));

    std::vector<std::uint8_t> pgen;
    for (const auto& pr : opts.presets) {
      append_u16(pgen, 41u);
      append_u16(pgen, pr.inst_idx);
    }
    append_u16(pgen, 0u);
    append_u16(pgen, 0u);
    append_chunk(pdta_body, "pgen", pgen);

    std::vector<std::uint8_t> inst;
    append_str20(inst, "SineInst");
    append_u16(inst, 0u);
    if (!opts.omit_eoi) {
      append_str20(inst, "EOI");
      append_u16(inst, 1u);
    }
    append_chunk(pdta_body, "inst", inst);

    std::vector<std::uint8_t> ibag;
    append_u16(ibag, 0u);
    append_u16(ibag, 0u);
    append_u16(ibag, static_cast<std::uint16_t>(opts.inst_gens.size()));
    append_u16(ibag, 0u);
    append_chunk(pdta_body, "ibag", ibag);

    append_chunk(pdta_body, "imod", std::vector<std::uint8_t>(10u, 0u));

    std::vector<std::uint8_t> igen;
    for (const auto& g : opts.inst_gens) {
      append_u16(igen, g.oper);
      append_u16(igen, g.amount);
    }
    append_u16(igen, 0u);
    append_u16(igen, 0u);
    append_chunk(pdta_body, "igen", igen);

    std::vector<std::uint8_t> shdr;
    auto add_shdr = [&](std::string_view name, std::uint32_t start,
                        std::uint32_t end, std::uint32_t loop_s,
                        std::uint32_t loop_e, std::uint32_t rate,
                        std::uint8_t orig_pitch, std::uint16_t stype) {
      append_str20(shdr, name);
      append_u32(shdr, start);
      append_u32(shdr, end);
      append_u32(shdr, loop_s);
      append_u32(shdr, loop_e);
      append_u32(shdr, rate);
      shdr.push_back(orig_pitch);
      shdr.push_back(0u);
      append_u16(shdr, 0u);
      append_u16(shdr, stype);
    };
    add_shdr("SineWave", opts.shdr_start, opts.shdr_end, opts.shdr_loop_s,
             opts.shdr_loop_e, 44100u, opts.shdr_orig_pitch,
             opts.shdr_sample_type);
    if (!opts.omit_eos) {
      add_shdr("EOS", 0u, 0u, 0u, 0u, 0u, 0u, 0u);
    }
    append_chunk(pdta_body, "shdr", shdr);
  }

  std::vector<std::uint8_t> sfbk_lists;
  append_list(sfbk_lists, "INFO", info_body);
  append_list(sfbk_lists, "sdta", sdta_body);
  append_list(sfbk_lists, "pdta", pdta_body);

  std::vector<std::uint8_t> riff;
  append_fourcc(riff, "RIFF");
  append_u32(riff, static_cast<std::uint32_t>(4u + sfbk_lists.size()));
  append_fourcc(riff, "sfbk");
  append_bytes(riff, sfbk_lists);
  return riff;
}

std::vector<std::uint8_t> build_minimal_test_sf2(bool include_presets = true) {
  Sf2BuildOpts opts;
  if (!include_presets) {
    opts.presets.clear();
  }
  return build_custom_test_sf2(opts);
}

struct RecordingMidiSink final : public pal::MidiEventSink {
  struct Ev {
    char kind = 0;
    std::uint8_t ch = 0;
    std::uint8_t a = 0;
    std::uint8_t b = 0;
    std::uint16_t u14 = 0;
  };
  std::vector<Ev> events;
  int gm_resets = 0;
  int all_offs = 0;
  int last_vol = 100;
  bool last_realtime = true;

  void note_on(std::uint8_t ch, std::uint8_t k, std::uint8_t v) override {
    events.push_back({'N', ch, k, v, 0});
  }
  void note_off(std::uint8_t ch, std::uint8_t k, std::uint8_t v) override {
    events.push_back({'n', ch, k, v, 0});
  }
  void poly_pressure(std::uint8_t ch, std::uint8_t k, std::uint8_t v) override {
    events.push_back({'A', ch, k, v, 0});
  }
  void control_change(std::uint8_t ch, std::uint8_t cc,
                      std::uint8_t v) override {
    events.push_back({'B', ch, cc, v, 0});
  }
  void program_change(std::uint8_t ch, std::uint8_t p) override {
    events.push_back({'C', ch, p, 0, 0});
  }
  void channel_pressure(std::uint8_t ch, std::uint8_t v) override {
    events.push_back({'D', ch, v, 0, 0});
  }
  void pitch_bend(std::uint8_t ch, std::uint16_t v14) override {
    events.push_back({'E', ch, 0, 0, v14});
  }
  void gm_reset() override { ++gm_resets; }
  void all_sound_off() override { ++all_offs; }
  void set_volume_percent(int pct) noexcept override { last_vol = pct; }
  void set_realtime_output_enabled(bool en) noexcept override {
    last_realtime = en;
  }
  bool renders_to_mixer() const noexcept override { return false; }
  void render_stereo_f32(float*, std::uint32_t) override {}
  std::string_view backend_name() const noexcept override { return "Rec"; }
};

struct NanInfMidiSink final : public pal::MidiEventSink {
  void note_on(std::uint8_t, std::uint8_t, std::uint8_t) override {}
  void note_off(std::uint8_t, std::uint8_t, std::uint8_t) override {}
  void poly_pressure(std::uint8_t, std::uint8_t, std::uint8_t) override {}
  void control_change(std::uint8_t, std::uint8_t, std::uint8_t) override {}
  void program_change(std::uint8_t, std::uint8_t) override {}
  void channel_pressure(std::uint8_t, std::uint8_t) override {}
  void pitch_bend(std::uint8_t, std::uint16_t) override {}
  void gm_reset() override {}
  void all_sound_off() override {}
  void set_volume_percent(int) noexcept override {}
  void set_realtime_output_enabled(bool) noexcept override {}
  bool renders_to_mixer() const noexcept override { return true; }
  void render_stereo_f32(float* dst, std::uint32_t frames) override {
    for (std::uint32_t i = 0; i < frames; ++i) {
      if (i % 3u == 0u) {
        dst[i * 2u + 0u] = std::numeric_limits<float>::quiet_NaN();
        dst[i * 2u + 1u] = std::numeric_limits<float>::infinity();
      } else if (i % 3u == 1u) {
        dst[i * 2u + 0u] = -std::numeric_limits<float>::infinity();
        dst[i * 2u + 1u] = 10.0f;
      } else {
        dst[i * 2u + 0u] = -10.0f;
        dst[i * 2u + 1u] = 0.25f;
      }
    }
  }
  std::string_view backend_name() const noexcept override { return "NanInf"; }
};

void test_general_midi_and_mpu401() {
  using namespace pal;

  // 1. Mpu401Device UART handshake, MIDI 1.0 running status, SysEx & 0x05 quirk
  {
    Mpu401Device mpu;
    RecordingMidiSink sink;
    EXT_TRUE(mpu.sink() == nullptr);
    mpu.reset(true);  // safe with null sink

    // Null-sink safety across non-UART 0x05, 0xFF, 0x3F, and all MIDI events
    mpu.port_out8(Mpu401Device::kStatusPort, 0x05u);
    EXT_EQ(mpu.port_in8(Mpu401Device::kDataPort), Mpu401Device::kAckByte);
    mpu.port_out8(Mpu401Device::kStatusPort, 0xFFu);
    EXT_EQ(mpu.port_in8(Mpu401Device::kDataPort), Mpu401Device::kAckByte);
    mpu.port_out8(Mpu401Device::kStatusPort, 0x3Fu);
    EXT_EQ(mpu.port_in8(Mpu401Device::kDataPort), Mpu401Device::kAckByte);
    for (std::uint8_t b : std::initializer_list<std::uint8_t>{
             0x90u, 60u, 100u, 0x90u, 60u, 0u, 0x80u, 60u, 0u, 0xA0u, 60u, 10u,
             0xB0u, 123u, 0u, 0xC0u, 1u, 0xD0u, 2u, 0xE0u, 0u, 64u,
             0xF0u, 0x7Eu, 0x7Fu, 0x09u, 0x01u, 0xF7u, 0xFFu}) {
      mpu.port_out8(Mpu401Device::kDataPort, b);
    }
    mpu.port_out8(Mpu401Device::kStatusPort, 0x05u);
    for (std::uint8_t b : std::initializer_list<std::uint8_t>{0xB0u, 123u, 0u}) {
      mpu.port_out8(Mpu401Device::kDataPort, b);
    }
    EXT_EQ(mpu.note_on_count(), 1u);
    EXT_EQ(mpu.pitch_bend_count(), 1u);
    EXT_EQ(mpu.sysex_reset_count(), 1u);

    mpu.set_sink(&sink);
    EXT_TRUE(mpu.sink() == &sink);
    mpu.reset(false);  // reset state/counters without emitting gm_reset to sink
    EXT_EQ(sink.gm_resets, 0);
    EXT_EQ(mpu.event_count(), 0u);
    EXT_EQ(mpu.port_in8(Mpu401Device::kStatusPort), Mpu401Device::kStatusEmpty);
    EXT_EQ(mpu.port_in8(0x0332u), 0xFFu);

    // Non-UART commands push 0xFE ACK up to FIFO capacity (16 bytes)
    for (int i = 0; i < 20; ++i) {
      mpu.port_out8(Mpu401Device::kStatusPort, 0xD0u);
    }
    EXT_EQ(mpu.port_in8(Mpu401Device::kStatusPort),
           Mpu401Device::kStatusDataReady);
    for (int i = 0; i < 16; ++i) {
      EXT_EQ(mpu.port_in8(Mpu401Device::kDataPort), Mpu401Device::kAckByte);
    }
    EXT_EQ(mpu.port_in8(Mpu401Device::kStatusPort), Mpu401Device::kStatusEmpty);
    EXT_EQ(mpu.port_in8(Mpu401Device::kDataPort), Mpu401Device::kAckByte);

    // Hardware reset (0xFF) + Enter UART (0x3F)
    mpu.port_out8(Mpu401Device::kStatusPort, 0xFFu);
    EXT_TRUE(!mpu.uart_mode());
    EXT_EQ(sink.gm_resets, 1);
    EXT_EQ(mpu.port_in8(Mpu401Device::kDataPort), Mpu401Device::kAckByte);

    mpu.port_out8(Mpu401Device::kStatusPort, 0x3Fu);
    EXT_TRUE(mpu.uart_mode());
    EXT_EQ(mpu.port_in8(Mpu401Device::kDataPort), Mpu401Device::kAckByte);
    EXT_EQ(mpu.port_in8(Mpu401Device::kStatusPort), Mpu401Device::kStatusEmpty);
    // Arbitrary status command while in UART mode does not push ACK
    mpu.port_out8(Mpu401Device::kStatusPort, 0xD0u);
    EXT_EQ(mpu.port_in8(Mpu401Device::kStatusPort), Mpu401Device::kStatusEmpty);

    auto send_bytes = [&](std::initializer_list<std::uint8_t> bytes) {
      for (std::uint8_t b : bytes) {
        mpu.port_out8(Mpu401Device::kDataPort, b);
      }
    };

    // Orphan data byte before any status is ignored
    send_bytes({0x3Cu, 0x64u});
    EXT_EQ(sink.events.size(), 0u);

    // Running status Note On + real-time 0xF8 interleaved + vel=0 -> Note Off
    send_bytes({0x92u, 0x3Cu, 0xF8u, 0x64u, 0x3Cu, 0x00u});
    // Explicit Note Off, Poly Pressure, CC, Program Change (running), Ch Pressure, Pitch Bend
    send_bytes({0x82u, 0x40u, 0x20u,
                0xA3u, 0x3Cu, 0x55u,
                0xB4u, 0x07u, 0x7Fu,
                0xC5u, 0x18u, 0x19u,
                0xD6u, 0x42u,
                0xE1u, 0x12u, 0x55u});
    EXT_EQ(sink.events.size(), 9u);
    EXT_EQ(sink.events[0].kind, 'N');
    EXT_EQ(sink.events[0].ch, 2u);
    EXT_EQ(sink.events[0].a, 0x3Cu);
    EXT_EQ(sink.events[0].b, 0x64u);
    EXT_EQ(sink.events[1].kind, 'n');  // vel=0 Note On -> Note Off
    EXT_EQ(sink.events[2].kind, 'n');
    EXT_EQ(sink.events[3].kind, 'A');
    EXT_EQ(sink.events[4].kind, 'B');
    EXT_EQ(sink.events[5].kind, 'C');
    EXT_EQ(sink.events[6].kind, 'C');
    EXT_EQ(sink.events[6].a, 0x19u);
    EXT_EQ(sink.events[7].kind, 'D');
    EXT_EQ(sink.events[8].kind, 'E');
    EXT_EQ(sink.events[8].u14, static_cast<std::uint16_t>(0x12u | (0x55u << 7)));
    EXT_EQ(mpu.note_on_count(), 1u);
    EXT_EQ(mpu.pitch_bend_count(), 1u);

    // Truncated 2-byte Pitch Bend (only 1 data byte) followed by Note On recovers cleanly!
    sink.events.clear();
    send_bytes({0xE0u, 0x00u, 0x90u, 0x45u, 0x50u});
    EXT_EQ(sink.events.size(), 1u);
    EXT_EQ(sink.events[0].kind, 'N');
    EXT_EQ(sink.events[0].a, 0x45u);

    // System Common (0xF1 1B, 0xF2 2B, 0xF3 1B, 0xF6 0B, stray 0xF7) clears running status
    sink.events.clear();
    send_bytes({0xF1u, 0x01u, 0x3Cu, 0x64u,
                0xF2u, 0x01u, 0x02u, 0x3Cu,
                0xF3u, 0x05u,
                0xF6u, 0x40u,
                0xF7u, 0x40u});
    EXT_EQ(sink.events.size(), 0u);

    // SysEx resets: GM1 On, GM Off, GM2 On, Roland GS, SoftStar VLQ GS, Yamaha XG
    const int base_resets = sink.gm_resets;
    send_bytes({0xF0u, 0x7Eu, 0x7Fu, 0x09u, 0x01u, 0xF7u});
    send_bytes({0xF0u, 0x7Eu, 0x7Fu, 0x09u, 0x02u, 0xF7u});
    send_bytes({0xF0u, 0x7Eu, 0x7Fu, 0x09u, 0x03u, 0xF7u});
    send_bytes({0xF0u, 0x41u, 0x10u, 0x42u, 0x12u, 0x40u, 0x00u, 0x7Fu, 0x00u, 0x41u, 0xF7u});
    send_bytes({0xF0u, 0x0Au, 0x41u, 0x10u, 0x42u, 0x12u, 0x40u, 0x00u, 0x7Fu, 0x00u, 0x41u, 0xF7u});
    send_bytes({0xF0u, 0x43u, 0x10u, 0x4Cu, 0x00u, 0x00u, 0x7Eu, 0x00u, 0xF7u});
    // Non-reset, empty, and 1-byte SysEx ignored
    send_bytes({0xF0u, 0x41u, 0x10u, 0x42u, 0x12u, 0x40u, 0x00u, 0x04u, 0x7Fu, 0x3Du, 0xF7u});
    send_bytes({0xF0u, 0xF7u});
    send_bytes({0xF0u, 0x01u, 0xF7u});
    EXT_EQ(sink.gm_resets - base_resets, 6);
    EXT_EQ(mpu.sysex_reset_count(), 6u);

    // Oversized SysEx (> 64 bytes) drains safely without overflow
    mpu.port_out8(Mpu401Device::kDataPort, 0xF0u);
    for (int i = 0; i < 80; ++i) {
      mpu.port_out8(Mpu401Device::kDataPort, 0x41u);
    }
    mpu.port_out8(Mpu401Device::kDataPort, 0xF7u);
    EXT_EQ(mpu.sysex_reset_count(), 6u);

    // Prematurely terminated SysEx (interrupted by 0x91 without F7) dispatches Note On
    sink.events.clear();
    send_bytes({0xF0u, 0x7Eu, 0x7Fu, 0x91u, 0x48u, 0x60u});
    EXT_EQ(sink.events.size(), 1u);
    EXT_EQ(sink.events[0].kind, 'N');
    EXT_EQ(sink.events[0].ch, 1u);

    // Wire-level 0xFF System Reset on data port
    const int before_wire_ff = sink.gm_resets;
    mpu.port_out8(Mpu401Device::kDataPort, 0xFFu);
    EXT_EQ(sink.gm_resets, before_wire_ff + 1);

    // SoftStar MPU401.DRV 0x05 track-stop loop across all 16 channels:
    // CC 64=0 must precede CC 123=0 on EVERY channel even when 0xB0|ch, 64, 0
    // is mistakenly written to port 0x0331!
    sink.events.clear();
    mpu.port_out8(Mpu401Device::kStatusPort, 0x05u);
    for (std::uint8_t ch = 0u; ch < 16u; ++ch) {
      mpu.port_out8(Mpu401Device::kDataPort, static_cast<std::uint8_t>(0xB0u | ch));
      mpu.port_out8(Mpu401Device::kDataPort, 123u);
      mpu.port_out8(Mpu401Device::kDataPort, 0u);
      mpu.port_out8(Mpu401Device::kStatusPort, static_cast<std::uint8_t>(0xB0u | ch));
      mpu.port_out8(Mpu401Device::kStatusPort, 64u);
      mpu.port_out8(Mpu401Device::kStatusPort, 0u);
    }
    EXT_EQ(sink.events.size(), 32u);
    for (std::size_t ch = 0u; ch < 16u; ++ch) {
      EXT_EQ(sink.events[ch * 2u + 0u].ch, ch);
      EXT_EQ(sink.events[ch * 2u + 0u].a, 64u);
      EXT_EQ(sink.events[ch * 2u + 1u].ch, ch);
      EXT_EQ(sink.events[ch * 2u + 1u].a, 123u);
    }

    // Auto-clear after ch==15: a subsequent CC 64=127 + CC 123=0 before any Note On
    // must NOT inject a spurious CC 64=0!
    sink.events.clear();
    send_bytes({0xB0u, 64u, 127u, 0xB0u, 123u, 0u});
    EXT_EQ(sink.events.size(), 2u);
    EXT_EQ(sink.events[0].a, 64u);
    EXT_EQ(sink.events[0].b, 127u);
    EXT_EQ(sink.events[1].a, 123u);

    // Explicit CC 64 on data port also clears stop_prelude_active_
    sink.events.clear();
    mpu.port_out8(Mpu401Device::kStatusPort, 0x05u);
    send_bytes({0xB2u, 64u, 127u, 0xB2u, 123u, 0u});
    EXT_EQ(sink.events.size(), 2u);
    EXT_EQ(sink.events[0].a, 64u);
    EXT_EQ(sink.events[1].a, 123u);

    // Note On also clears stop_prelude_active_
    sink.events.clear();
    mpu.port_out8(Mpu401Device::kStatusPort, 0x05u);
    send_bytes({0x90u, 60u, 100u, 0xB0u, 123u, 0u});
    EXT_EQ(sink.events.size(), 2u);
    EXT_EQ(sink.events[0].kind, 'N');
    EXT_EQ(sink.events[1].a, 123u);

    mpu.reset(true);
    EXT_EQ(mpu.event_count(), 0u);
  }

  // 2. StereoRoomReverb, TsfMidiSynth, Malformed SF2 / UBSan corpus, & Discovery
  {
    MusicMode mm = MusicMode::Opl;
    EXT_TRUE(parse_music_mode("midi", mm) && mm == MusicMode::Midi);
    EXT_TRUE(parse_music_mode("GM", mm) && mm == MusicMode::Midi);
    EXT_TRUE(parse_music_mode("mpu401", mm) && mm == MusicMode::Midi);
    EXT_TRUE(parse_music_mode("opl", mm) && mm == MusicMode::Opl);
    EXT_TRUE(parse_music_mode("OPL2", mm) && mm == MusicMode::Opl);
    EXT_TRUE(parse_music_mode("fm", mm) && mm == MusicMode::Opl);
    EXT_TRUE(parse_music_mode("rix", mm) && mm == MusicMode::Opl);
    EXT_TRUE(!parse_music_mode("invalid", mm));
    EXT_EQ(std::string_view(music_mode_name(MusicMode::Midi)), "midi");
    EXT_EQ(std::string_view(music_mode_name(MusicMode::Opl)), "opl");
#ifndef _WIN32
    EXT_TRUE(try_create_winmm_midi_synth() == nullptr);
#endif

    // StereoRoomReverb multi-rate scaling, NaN/Inf immunity, & dry slew auto-reset
    StereoRoomReverb rev48(48000);
    EXT_EQ(rev48.sample_rate(), 48000);
    rev48.set_sample_rate(96000);
    EXT_EQ(rev48.sample_rate(), 96000);
    rev48.set_sample_rate(192000);  // clamps safely to 96000
    EXT_EQ(rev48.sample_rate(), 96000);
    rev48.set_sample_rate(1000);    // clamps safely to 8000
    EXT_EQ(rev48.sample_rate(), 8000);

    StereoRoomReverb rev;
    rev.process_inplace(nullptr, 16u);
    std::vector<float> stereo(4096u, 0.0f);
    rev.process_inplace(stereo.data(), 0u);
    // Dry bypass when send == 0 and tail == 0 (including NaN/Inf sanitization!)
    rev.set_send_level(0u);
    rev.reset();
    EXT_TRUE(rev.target_wet() == 0.0f);
    stereo[0] = std::numeric_limits<float>::quiet_NaN();
    stereo[1] = std::numeric_limits<float>::infinity();
    stereo[2] = -std::numeric_limits<float>::infinity();
    stereo[3] = 0.5f;
    rev.process_inplace(stereo.data(), 64u);
    EXT_TRUE(stereo[0] == 0.0f && stereo[1] == 0.0f && stereo[2] == 0.0f);
    EXT_TRUE(stereo[3] == 0.5f && rev.tail_energy() == 0.0f);

    // Active wet reverb tail across > 1500 frames + NaN/Inf input immunity
    rev.set_send_level(127u);
    std::fill(stereo.begin(), stereo.end(), 0.0f);
    stereo[0] = std::numeric_limits<float>::quiet_NaN();
    stereo[1] = -std::numeric_limits<float>::infinity();
    for (std::size_t i = 1; i < 200; ++i) {
      stereo[i * 2u] = 0.75f;
      stereo[i * 2u + 1u] = 0.75f;
    }
    rev.process_inplace(stereo.data(), 2048u);
    EXT_TRUE(std::isfinite(rev.tail_energy()) && rev.tail_energy() > 0.0f);
    bool wet_tail_nonzero = false;
    for (std::size_t i = 0u; i < 2048u; ++i) {
      EXT_TRUE(std::isfinite(stereo[i * 2u]) &&
               std::isfinite(stereo[i * 2u + 1u]));
      if (i >= 1400u && (std::fabs(stereo[i * 2u]) > 1e-5f ||
                         std::fabs(stereo[i * 2u + 1u]) > 1e-5f)) {
        wet_tail_nonzero = true;
      }
    }
    EXT_TRUE(wet_tail_nonzero);

    // Slewing send_level to 0 automatically resets comb/allpass state once cur_wet_ <= 1e-6f
    rev.set_send_level(0u);
    std::fill(stereo.begin(), stereo.end(), 0.0f);
    for (int blk = 0; blk < 6; ++blk) {
      rev.process_inplace(stereo.data(), 2048u);
    }
    EXT_TRUE(rev.tail_energy() == 0.0f);

    // Malformed .sf2 & UBSan corpus
    std::string err;
    EXT_TRUE(TsfMidiSynth::create_from_memory({}, 44100, &err) == nullptr);
    EXT_TRUE(!err.empty());
    const std::vector<std::uint8_t> bad_sf2 = {'N', 'O', 'T', '_', 'S', 'F', '2'};
    err.clear();
    EXT_TRUE(TsfMidiSynth::create_from_memory(bad_sf2, 44100, &err) == nullptr);
    EXT_TRUE(!err.empty());

    // RIFF size < 4, RIFF size > 512 MB, and LIST size < 4
    const std::array<std::uint8_t, 16> riff_tiny = {
        'R', 'I', 'F', 'F', 2u, 0u, 0u, 0u, 's', 'f', 'b', 'k'};
    EXT_TRUE(TsfMidiSynth::create_from_memory(riff_tiny, 44100) == nullptr);
    const std::array<std::uint8_t, 24> riff_huge = {
        'R', 'I', 'F', 'F', 0x00u, 0x00u, 0x00u, 0x30u, 's', 'f', 'b', 'k'};
    EXT_TRUE(TsfMidiSynth::create_from_memory(riff_huge, 44100) == nullptr);
    const std::array<std::uint8_t, 20> list_tiny = {
        'R', 'I', 'F', 'F', 12u, 0u, 0u, 0u, 's', 'f',
        'b', 'k', 'L', 'I', 'S', 'T', 2u, 0u, 0u, 0u};
    EXT_TRUE(TsfMidiSynth::create_from_memory(list_tiny, 44100) == nullptr);

    const auto empty_presets_sf2 = build_minimal_test_sf2(false);
    EXT_TRUE(TsfMidiSynth::create_from_memory(empty_presets_sf2, 44100) ==
             nullptr);

    const auto valid_sf2 = build_minimal_test_sf2(true);
    for (std::size_t trunc_len : {std::size_t{8}, std::size_t{24},
                                  std::size_t{64}, valid_sf2.size() / 2u,
                                  valid_sf2.size() - 5u}) {
      EXT_TRUE(TsfMidiSynth::create_from_memory(
                   std::span<const std::uint8_t>(valid_sf2.data(), trunc_len),
                   44100) == nullptr);
    }

    // Hydra structural bounds, SF3 (0x10 / OggS), and ROM sample rejection vs safe clamping
    {
      auto expect_reject = [](const Sf2BuildOpts& o) {
        const auto bytes = build_custom_test_sf2(o);
        EXT_TRUE(TsfMidiSynth::create_from_memory(bytes, 44100) == nullptr);
      };
      {
        Sf2BuildOpts o;
        o.presets = {{"Sine", 0u, 0u, 0u}};
        o.omit_eop = true;  // phdrNum == 1 < 2 -> rejected!
        expect_reject(o);
      }
      { Sf2BuildOpts o; o.omit_eoi = true; expect_reject(o); }
      { Sf2BuildOpts o; o.omit_eos = true; expect_reject(o); }
      { Sf2BuildOpts o; o.oob_pbag_gen = true; expect_reject(o); }
      { Sf2BuildOpts o; o.non_monotonic_pbag = true; expect_reject(o); }
      { Sf2BuildOpts o; o.shdr_sample_type = 0x0011u; expect_reject(o); }
      { Sf2BuildOpts o; o.oggs_magic_in_smpl = true; expect_reject(o); }
      { Sf2BuildOpts o; o.shdr_sample_type = 0x8001u; expect_reject(o); }

      // Sentinel GenInstrument/GenSampleID and inverted/past-EOF shdr bounds are
      // safely skipped/clamped without OOB reads during load or voice synthesis!
      auto expect_safe_clamp = [](const Sf2BuildOpts& o) {
        const auto bytes = build_custom_test_sf2(o);
        auto s = TsfMidiSynth::create_from_memory(bytes, 44100);
        EXT_TRUE(s != nullptr);
        s->note_on(0u, 60u, 127u);
        std::array<float, 128> buf{};
        s->render_stereo_f32(buf.data(), 64u);
        for (float v : buf) EXT_TRUE(std::isfinite(v));
      };
      { Sf2BuildOpts o; o.presets = {{"BadInst", 0u, 0u, 1u}}; expect_safe_clamp(o); }
      { Sf2BuildOpts o; o.inst_gens = {{53u, 1u}}; expect_safe_clamp(o); }
      { Sf2BuildOpts o; o.shdr_start = 50u; o.shdr_end = 40u; expect_safe_clamp(o); }
      { Sf2BuildOpts o; o.shdr_start = 0u; o.shdr_end = 200u; expect_safe_clamp(o); }
    }

    ExtTempDir td("pal_midi_cov");
    err.clear();
    EXT_TRUE(TsfMidiSynth::create_from_file(td.path / "missing.sf2", 44100,
                                            &err) == nullptr);
    EXT_TRUE(!err.empty());
    ext_write_bytes(td.path / "empty.sf2", {});
    err.clear();
    EXT_TRUE(TsfMidiSynth::create_from_file(td.path / "empty.sf2", 44100,
                                            &err) == nullptr);
    EXT_TRUE(!err.empty());
    // Truncated SF2 on disk exercises streaming read/skip bounds checks
    ext_write_bytes(td.path / "trunc_half.sf2",
                    std::vector<std::uint8_t>(valid_sf2.begin(),
                                              valid_sf2.begin() + valid_sf2.size() / 2u));
    EXT_TRUE(TsfMidiSynth::create_from_file(td.path / "trunc_half.sf2", 44100,
                                            &err) == nullptr);

    // Odd-sized INFO INAM chunk (RIFF 1-byte pad alignment) loads cleanly via memory & file!
    {
      Sf2BuildOpts odd_opts;
      odd_opts.odd_inam_pad = true;
      const auto odd_sf2 = build_custom_test_sf2(odd_opts);
      EXT_TRUE(TsfMidiSynth::create_from_memory(odd_sf2, 44100) != nullptr);
      const auto odd_file = td.path / "odd_inam.sf2";
      ext_write_bytes(odd_file, odd_sf2);
      EXT_TRUE(TsfMidiSynth::create_from_file(odd_file, 44100) != nullptr);
    }

    // UBSan extreme envelope/pitch/1-sample-loop & unlooped EOF guard stress
    {
      Sf2BuildOpts ext_opts;
      ext_opts.inst_gens = {
          {8u, 8500u},   // InitialFilterFc
          {35u, 32767u}, // AttackVolEnv (+32767 timecents)
          {36u, 32767u}, // HoldVolEnv
          {39u, 32767u}, // KeynumToVolEnvHold
          {40u, 32767u}, // KeynumToVolEnvDecay
          {58u, 255u},   // OverridingRootKey
          {54u, 1u},     // SampleModes = 1 (loop)
          {53u, 0u},     // SampleID = 0
      };
      ext_opts.shdr_orig_pitch = 255u;
      ext_opts.shdr_start = 0u;
      ext_opts.shdr_end = 10u;
      ext_opts.shdr_loop_s = 1u;
      ext_opts.shdr_loop_e = 2u;  // loopLen == 1!
      const auto ext_sf2 = build_custom_test_sf2(ext_opts);
      auto ext_synth = TsfMidiSynth::create_from_memory(ext_sf2, 44100);
      EXT_TRUE(ext_synth != nullptr);
      // Set RPN 0 pitch-bend sensitivity = 96 semitones + max pitch bend
      ext_synth->control_change(0u, 101u, 0u);
      ext_synth->control_change(0u, 100u, 0u);
      ext_synth->control_change(0u, 6u, 96u);
      ext_synth->control_change(0u, 38u, 0u);
      ext_synth->pitch_bend(0u, 16383u);
      ext_synth->note_on(0u, 127u, 127u);
      std::vector<float> ext_pcm(512u * 2u, 0.0f);
      ext_synth->render_stereo_f32(ext_pcm.data(), 512u);
      ext_synth->note_off(0u, 127u, 0u);
      ext_synth->render_stereo_f32(ext_pcm.data(), 512u);
      for (float v : ext_pcm) {
        EXT_TRUE(std::isfinite(v));
      }

      // Unlooped sample reaching exact fontSampleCount (146) exercises guard sample
      Sf2BuildOpts eof_opts;
      eof_opts.inst_gens = {{54u, 0u}, {53u, 0u}};
      eof_opts.shdr_start = 0u;
      eof_opts.shdr_end = 146u;
      eof_opts.shdr_loop_s = 0u;
      eof_opts.shdr_loop_e = 0u;
      auto eof_synth = TsfMidiSynth::create_from_memory(
          build_custom_test_sf2(eof_opts), 44100);
      EXT_TRUE(eof_synth != nullptr);
      eof_synth->note_on(0u, 72u, 127u);
      eof_synth->render_stereo_f32(ext_pcm.data(), 512u);
      for (float v : ext_pcm) {
        EXT_TRUE(std::isfinite(v));
      }

      // 8 kHz high-rate triangle LFO (`freqModLFO=4500` / `freqVibLFO=4500` +
      // `modLfoToVolume=960`) regression test: `|delta| * 64 == 3.52 > 2.0`
      // must stay strictly bounded in `[-1, 1]` across 64 blocks without `±Inf`/`NaN`,
      // plus 192 kHz -> 96 kHz sample-rate clamp + `all_sound_off()` drain!
      Sf2BuildOpts lfo_opts;
      lfo_opts.inst_gens = {
          {5u, 1200u},   // ModLfoToPitch
          {6u, 1200u},   // VibLfoToPitch
          {10u, 2400u},  // ModLfoToFilterFc
          {13u, 960u},   // ModLfoToVolume (+96 dB max swing)
          {22u, 4500u},  // FreqModLFO (max 4500 cents = 110 Hz)
          {24u, 4500u},  // FreqVibLFO (max 4500 cents = 110 Hz)
          {54u, 1u},     // SampleModes = 1 (loop)
          {53u, 0u},     // SampleID = 0
      };
      const auto lfo_sf2 = build_custom_test_sf2(lfo_opts);
      auto lfo_synth8k = TsfMidiSynth::create_from_memory(lfo_sf2, 8000);
      EXT_TRUE(lfo_synth8k != nullptr);
      lfo_synth8k->control_change(0u, 91u, 0u);
      lfo_synth8k->note_on(0u, 60u, 127u);
      std::vector<float> lfo_pcm(4096u * 2u, 0.0f);
      lfo_synth8k->render_stereo_f32(lfo_pcm.data(), 4096u);
      float lfo_peak = 0.0f;
      for (float v : lfo_pcm) {
        EXT_TRUE(std::isfinite(v));
        EXT_TRUE(std::fabs(v) <= 100000.0f);
        lfo_peak = std::max(lfo_peak, std::fabs(v));
      }
      EXT_TRUE(lfo_peak > 0.01f);

      auto lfo_synth_hi = TsfMidiSynth::create_from_memory(lfo_sf2, 192000);
      EXT_TRUE(lfo_synth_hi != nullptr);
      lfo_synth_hi->note_on(0u, 60u, 127u);
      lfo_synth_hi->render_stereo_f32(lfo_pcm.data(), 256u);
      lfo_synth_hi->all_sound_off();
      std::fill(lfo_pcm.begin(), lfo_pcm.begin() + 256u, 0.0f);
      lfo_synth_hi->render_stereo_f32(lfo_pcm.data(), 128u);
      for (std::size_t i = 0; i < 256u; ++i) {
        EXT_EQ(lfo_pcm[i], 0.0f);
      }
    }

    // Drum vs Melodic preset isolation & GS Bank Select (`CC 0` + `CC 32=0`)
    {
      // Melodic-only SF2: Ch 9 percussion must mute cleanly rather than cross-triggering Bank 0!
      Sf2BuildOpts mel_only;
      mel_only.presets = {{"Mel", 0u, 0u, 0u}};
      auto mel_synth = TsfMidiSynth::create_from_memory(
          build_custom_test_sf2(mel_only), 44100);
      EXT_TRUE(mel_synth != nullptr);
      mel_synth->program_change(9u, 16u);
      mel_synth->note_on(9u, 36u, 127u);
      std::vector<float> iso_pcm(256u * 2u, 0.0f);
      mel_synth->render_stereo_f32(iso_pcm.data(), 256u);
      float drm_peak = 0.0f;
      for (float v : iso_pcm) drm_peak = std::max(drm_peak, std::fabs(v));
      EXT_TRUE(drm_peak == 0.0f);
      mel_synth->note_on(0u, 60u, 120u);
      mel_synth->render_stereo_f32(iso_pcm.data(), 256u);
      float mel_peak = 0.0f;
      for (float v : iso_pcm) mel_peak = std::max(mel_peak, std::fabs(v));
      EXT_TRUE(mel_peak > 0.01f);

      // Drum-only SF2: Ch 0 melodic must mute cleanly rather than cross-triggering Bank 128!
      Sf2BuildOpts drm_only;
      drm_only.presets = {{"Drm", 0u, 128u, 0u}};
      auto drm_synth = TsfMidiSynth::create_from_memory(
          build_custom_test_sf2(drm_only), 44100);
      EXT_TRUE(drm_synth != nullptr);
      drm_synth->program_change(0u, 0u);
      drm_synth->note_on(0u, 60u, 127u);
      std::fill(iso_pcm.begin(), iso_pcm.end(), 0.0f);
      drm_synth->render_stereo_f32(iso_pcm.data(), 256u);
      mel_peak = 0.0f;
      for (float v : iso_pcm) mel_peak = std::max(mel_peak, std::fabs(v));
      EXT_TRUE(mel_peak == 0.0f);
      drm_synth->note_on(9u, 36u, 120u);
      drm_synth->render_stereo_f32(iso_pcm.data(), 256u);
      drm_peak = 0.0f;
      for (float v : iso_pcm) drm_peak = std::max(drm_peak, std::fabs(v));
      EXT_TRUE(drm_peak > 0.01f);

      // Multi-bank SF2: GS Bank Select (`CC 0` MSB + `CC 32 = 0`) & RP-015 `CC 121`
      Sf2BuildOpts mb_opts;
      mb_opts.presets = {
          {"GM0", 0u, 0u, 0u},
          {"Var1", 0u, 1u, 0u},
          {"Var8", 0u, 8u, 0u},
          {"Drum", 0u, 128u, 0u},
      };
      mb_opts.inst_gens = {
          {38u, static_cast<std::uint16_t>(static_cast<std::int16_t>(-7200))},
          {54u, 1u},
          {53u, 0u},
      };
      auto mb_synth = TsfMidiSynth::create_from_memory(
          build_custom_test_sf2(mb_opts), 44100);
      EXT_TRUE(mb_synth != nullptr);
      mb_synth->control_change(0u, 0u, 8u);
      mb_synth->control_change(0u, 32u, 0u);
      mb_synth->program_change(0u, 0u);
      EXT_EQ(mb_synth->channel_preset_bank(0u), 8);

      // CC 0 = 1 + CC 32 = 0 selects Bank 1 (never collides with drum Bank 128!)
      mb_synth->control_change(0u, 0u, 1u);
      mb_synth->control_change(0u, 32u, 0u);
      mb_synth->program_change(0u, 0u);
      EXT_EQ(mb_synth->channel_preset_bank(0u), 1);

      // MMA RP-015 CC 121 (Reset All Controllers):
      // Preserves Bank (8), Program, CC 7 (Volume=90), CC 10 (hard-left Pan=0),
      // CC 91 (Reverb=0), and RPN 0 (12 semitones), while resetting CC 11 -> 127,
      // CC 64 -> 0 (releasing sustained voice), and pitch bend -> 8192!
      mb_synth->control_change(0u, 0u, 8u);
      mb_synth->control_change(0u, 32u, 0u);
      mb_synth->program_change(0u, 0u);
      mb_synth->control_change(0u, 7u, 90u);
      mb_synth->control_change(0u, 10u, 0u);   // hard left pan
      mb_synth->control_change(0u, 91u, 0u);   // dry reverb
      mb_synth->control_change(0u, 11u, 15u);  // low expression (will reset -> 127)
      mb_synth->control_change(0u, 64u, 127u); // sustain down (will reset -> 0)
      mb_synth->control_change(0u, 101u, 0u);
      mb_synth->control_change(0u, 100u, 0u);
      mb_synth->control_change(0u, 6u, 12u);   // RPN 0 = 12 semitones
      mb_synth->control_change(0u, 38u, 0u);
      mb_synth->pitch_bend(0u, 16383u);
      mb_synth->note_on(0u, 60u, 100u);
      mb_synth->note_off(0u, 60u, 0u);         // held by sustain

      mb_synth->control_change(0u, 121u, 0u);
      EXT_EQ(mb_synth->channel_preset_bank(0u), 8);
      EXT_EQ(mb_synth->channel_reverb_send(0u), 0u);

      // Because CC 64 was reset to 0, the sustained note releases to silence
      std::vector<float> rp_pcm(6144u * 2u, 0.0f);
      mb_synth->render_stereo_f32(rp_pcm.data(), 6144u);
      std::fill(rp_pcm.begin(), rp_pcm.begin() + 256u * 2u, 0.0f);
      mb_synth->render_stereo_f32(rp_pcm.data(), 256u);
      float after_rel_peak = 0.0f;
      for (std::size_t i = 0; i < 256u * 2u; ++i) {
        after_rel_peak = std::max(after_rel_peak, std::fabs(rp_pcm[i]));
      }
      EXT_EQ(after_rel_peak, 0.0f);

      // Fresh note confirms hard-left pan (CC 10=0) & volume (CC 7=90) preserved,
      // expression reset to 127, and pitch bend reset to center (8192) while RPN 0=12 kept!
      mb_synth->note_on(0u, 60u, 100u);
      std::fill(rp_pcm.begin(), rp_pcm.begin() + 512u * 2u, 0.0f);
      mb_synth->render_stereo_f32(rp_pcm.data(), 512u);
      float peak_l = 0.0f;
      float peak_r = 0.0f;
      int zc_center = 0;
      for (std::size_t i = 0; i < 512u; ++i) {
        peak_l = std::max(peak_l, std::fabs(rp_pcm[i * 2u + 0u]));
        peak_r = std::max(peak_r, std::fabs(rp_pcm[i * 2u + 1u]));
        if (i > 0u && ((rp_pcm[(i - 1u) * 2u] <= 0.0f && rp_pcm[i * 2u] > 0.0f) ||
                       (rp_pcm[(i - 1u) * 2u] >= 0.0f && rp_pcm[i * 2u] < 0.0f))) {
          ++zc_center;
        }
      }
      EXT_TRUE(peak_l > 0.02f && peak_r < 1e-5f);
      // Shifting pitch_bend to 16383 now bends +12 semitones (doubles frequency / zero crossings!)
      mb_synth->pitch_bend(0u, 16383u);
      std::fill(rp_pcm.begin(), rp_pcm.begin() + 512u * 2u, 0.0f);
      mb_synth->render_stereo_f32(rp_pcm.data(), 512u);
      int zc_up12 = 0;
      for (std::size_t i = 1u; i < 512u; ++i) {
        if ((rp_pcm[(i - 1u) * 2u] <= 0.0f && rp_pcm[i * 2u] > 0.0f) ||
            (rp_pcm[(i - 1u) * 2u] >= 0.0f && rp_pcm[i * 2u] < 0.0f)) {
          ++zc_up12;
        }
      }
      EXT_TRUE(zc_up12 >= zc_center + 6);
    }

    // Valid SoundFont load & full synthesis exercise
    const auto sf2_file = td.path / "exe" / "soundfont.sf2";
    ext_write_bytes(sf2_file, valid_sf2);
    auto synth = TsfMidiSynth::create_from_file(sf2_file, 44100, &err);
    EXT_TRUE(synth != nullptr);
    EXT_EQ(synth->preset_count(), 2);
    EXT_EQ(synth->backend_name(), "TinySoundFont");
    EXT_TRUE(synth->renders_to_mixer());
    EXT_EQ(synth->channel_preset_bank(0u), 0);
    EXT_EQ(synth->channel_preset_bank(9u), 128);
    EXT_EQ(synth->channel_preset_bank(99u), 0);
    EXT_EQ(synth->channel_reverb_send(99u), 0u);

    // Exercise update_reverb_target() count==0 fallback and pre-note reverb_configured_ path
    synth->note_on(0u, 60u, 100u);
    synth->control_change(0u, 120u, 0u);  // channel_active_[0]->false, count==0 -> default 40
    synth->control_change(2u, 91u, 90u);  // reverb_configured_[2]=true while no channel active
    synth->gm_reset();
    // Unused silent channels with CC 91=0 must NOT dilute active Ch 0 reverb!
    for (std::uint8_t ch = 1u; ch < 16u; ++ch) {
      synth->control_change(ch, 91u, 0u);
    }
    synth->control_change(0u, 91u, 127u);
    synth->note_on(0u, 60u, 120u);
    std::vector<float> active_rev_pcm(1600u * 2u, 0.0f);
    synth->render_stereo_f32(active_rev_pcm.data(), 200u);
    synth->note_off(0u, 60u, 0u);
    std::fill(active_rev_pcm.begin(), active_rev_pcm.end(), 0.0f);
    synth->render_stereo_f32(active_rev_pcm.data(), 1600u);
    float tail_after_off = 0.0f;
    for (std::size_t i = 1200u * 2u; i < 1600u * 2u; ++i) {
      tail_after_off = std::max(tail_after_off, std::fabs(active_rev_pcm[i]));
    }
    EXT_TRUE(tail_after_off > 1e-4f);
    synth->control_change(0u, 123u, 0u);  // channel_active_[0]->false via CC 123
    synth->gm_reset();

    // Channel 9 Bank 128 lock across CC 0, CC 32, Program Change, and CC 121
    synth->control_change(9u, 0u, 3u);
    synth->control_change(9u, 32u, 4u);
    synth->program_change(9u, 0u);
    EXT_EQ(synth->channel_preset_bank(9u), 128);
    synth->control_change(9u, 121u, 0u);
    EXT_EQ(synth->channel_preset_bank(9u), 128);

    // Out-of-bounds channel/key/CC guards + valid synthesis, sustain & reverb send
    synth->note_on(16u, 60u, 100u);
    synth->note_on(0u, 128u, 100u);
    synth->note_on(0u, 60u, 0u);
    synth->note_off(16u, 60u, 0u);
    synth->note_off(0u, 128u, 0u);
    synth->control_change(16u, 7u, 100u);
    synth->control_change(0u, 128u, 100u);
    synth->control_change(0u, 7u, 128u);
    synth->program_change(16u, 0u);
    synth->program_change(0u, 128u);
    synth->pitch_bend(16u, 8192u);
    synth->poly_pressure(0u, 60u, 40u);
    synth->channel_pressure(0u, 50u);
    synth->set_volume_percent(80);
    synth->set_realtime_output_enabled(false);
    synth->render_stereo_f32(nullptr, 64u);
    synth->render_stereo_f32(active_rev_pcm.data(), 0u);

    synth->program_change(0u, 0u);
    synth->control_change(0u, 91u, 100u);
    EXT_EQ(synth->channel_reverb_send(0u), 100u);
    synth->control_change(0u, 64u, 127u);  // Sustain pedal down
    synth->pitch_bend(0u, 12000u);
    synth->note_on(0u, 60u, 120u);
    synth->note_on(9u, 38u, 110u);  // Drum channel note simultaneously!

    std::vector<float> pcm(512u * 2u, 0.0f);
    synth->render_stereo_f32(pcm.data(), 512u);
    float peak = 0.0f;
    for (float v : pcm) {
      peak = std::max(peak, std::fabs(v));
    }
    EXT_TRUE(peak > 0.01f);

    // Note off while sustain is held keeps voice ringing until CC 64 = 0
    synth->note_off(0u, 60u, 0u);
    synth->note_off(9u, 38u, 0u);
    std::fill(pcm.begin(), pcm.end(), 0.0f);
    synth->render_stereo_f32(pcm.data(), 256u);
    float held_peak = 0.0f;
    for (float v : pcm) {
      held_peak = std::max(held_peak, std::fabs(v));
    }
    EXT_TRUE(held_peak > 0.01f);

    // Multi-chunk render (> 65536 frames loop)
    {
      std::vector<float> multi_chunk_pcm(70000u * 2u, 0.0f);
      synth->render_stereo_f32(multi_chunk_pcm.data(), 70000u);
      EXT_TRUE(std::isfinite(multi_chunk_pcm[69999u * 2u]));
    }

    // All Sound Off kills voices and clears reverb tail immediately
    synth->all_sound_off();
    std::fill(pcm.begin(), pcm.end(), 0.0f);
    synth->render_stereo_f32(pcm.data(), 128u);
    float silent_peak = 0.0f;
    for (float v : pcm) {
      silent_peak = std::max(silent_peak, std::fabs(v));
    }
    EXT_TRUE(silent_peak == 0.0f);

    // Deterministic SoundFont path discovery (hermetic env guard)
    struct ScopedEnv {
      const char* key;
      bool had = false;
      std::string prev;
      explicit ScopedEnv(const char* k) : key(k) {
        if (const char* v = std::getenv(k)) {
          had = true;
          prev = v;
        }
      }
      void set(const char* v) const {
#ifdef _WIN32
        _putenv_s(key, v ? v : "");
#else
        if (v != nullptr) setenv(key, v, 1);
        else unsetenv(key);
#endif
      }
      ~ScopedEnv() { set(had ? prev.c_str() : nullptr); }
    };
    ScopedEnv env_sf("PAL_SOUNDFONT");
    ScopedEnv env_nosys("PAL_NO_SYSTEM_SOUNDFONTS");
    ScopedEnv env_xdg("XDG_DATA_HOME");
    ScopedEnv env_home("HOME");
    env_sf.set(nullptr);
    env_nosys.set("1");

    // Explicit missing vs valid
    const auto miss_res = resolve_soundfont_path(td.path / "nope.sf2", {}, {}, false);
    EXT_TRUE(miss_res.path.empty() && !miss_res.error.empty());
    const auto exp_res = resolve_soundfont_path(sf2_file, {}, {}, false);
    EXT_TRUE(exp_res.error.empty() && exp_res.path == sf2_file &&
             exp_res.candidates.size() == 1u);

    // Bundle priority: soundfont.sf2 beats zzz.sf2; soundfonts/*.sf2 sorted
    ext_write_bytes(td.path / "exe" / "zzz.sf2", valid_sf2);
    const auto exe_res = resolve_soundfont_path({}, td.path / "exe", {}, false);
    EXT_EQ(exe_res.path.filename().string(), "soundfont.sf2");

    // Case-insensitive subdir ranking (soundfonts > SOUNDFONTS > SoundFonts > Soundfonts),
    // preferred uppercase GM.SF2 ahead of AAA_CORRUPT.sf2, case tie-breaker (DUP.SF2 vs dup.sf2),
    // non-.sf2 / 0-byte filtering, and exe_dir == game_dir candidate deduplication!
    const auto case_root = td.path / "case_bundle";
    ext_write_bytes(case_root / "SOUNDFONTS" / "AAA_CORRUPT.sf2", bad_sf2);
    ext_write_bytes(case_root / "SOUNDFONTS" / "GM.SF2", valid_sf2);
    ext_write_bytes(case_root / "soundfonts" / "dup.sf2", valid_sf2);
    ext_write_bytes(case_root / "soundfonts" / "DUP.SF2", valid_sf2);
    ext_write_bytes(case_root / "soundfonts" / "readme.txt", valid_sf2);
    ext_write_bytes(case_root / "soundfonts" / "empty.sf2", {});
    ext_write_bytes(case_root / "SoundFonts" / "extra1.sf2", valid_sf2);
    ext_write_bytes(case_root / "Soundfonts" / "extra2.sf2", valid_sf2);
    const auto case_res = resolve_soundfont_path({}, case_root, case_root, false);
#ifndef _WIN32
    // On case-sensitive POSIX: soundfonts/{DUP.SF2, dup.sf2}, SOUNDFONTS/{GM.SF2, AAA_CORRUPT.sf2},
    // SoundFonts/extra1.sf2, Soundfonts/extra2.sf2 — deduplicated across exe_dir & game_dir!
    EXT_EQ(case_res.candidates.size(), 6u);
    EXT_EQ(case_res.candidates[0].filename().string(), "DUP.SF2");
    EXT_EQ(case_res.candidates[1].filename().string(), "dup.sf2");
    EXT_EQ(case_res.candidates[2].filename().string(), "GM.SF2");
    EXT_EQ(case_res.candidates[3].filename().string(), "AAA_CORRUPT.sf2");
#else
    EXT_TRUE(!case_res.candidates.empty());
#endif

    // Uppercase SOUNDFONTS/GM.SF2 ranks ahead of SOUNDFONTS/AAA_CORRUPT.sf2 when alone
    const auto upper_game = td.path / "upper_game";
    ext_write_bytes(upper_game / "SOUNDFONTS" / "AAA_CORRUPT.sf2", bad_sf2);
    ext_write_bytes(upper_game / "SOUNDFONTS" / "GM.SF2", valid_sf2);
    const auto upper_res =
        resolve_soundfont_path({}, td.path / "empty_exe", upper_game, false);
    EXT_EQ(upper_res.path.filename().string(), "GM.SF2");
    EXT_EQ(upper_res.candidates.size(), 2u);

    // PAL_SOUNDFONT valid override vs invalid PAL_SOUNDFONT warning + fallback
    const auto env_sf2 = td.path / "env_override.sf2";
    ext_write_bytes(env_sf2, valid_sf2);
    const std::string env_sf2_u8 = util::path_to_utf8(env_sf2);
    env_sf.set(env_sf2_u8.c_str());
    const auto env_res =
        resolve_soundfont_path({}, td.path / "exe", upper_game, false);
    EXT_EQ(env_res.path, env_sf2);
    EXT_TRUE(env_res.warning.empty());

    const std::string bad_env_u8 = util::path_to_utf8(td.path / "missing_env.sf2");
    env_sf.set(bad_env_u8.c_str());
    const auto warn_res =
        resolve_soundfont_path({}, td.path / "empty_exe", upper_game, false);
    EXT_TRUE(!warn_res.warning.empty());
    EXT_EQ(warn_res.path.filename().string(), "GM.SF2");
    env_sf.set(nullptr);

#ifndef _WIN32
    // Hermetic XDG_DATA_HOME / HOME user-data discovery (with PAL_NO_SYSTEM_SOUNDFONTS=1)
    const auto fake_home = td.path / "home_dir";
    const auto abs_xdg = td.path / "xdg_abs";
    ext_write_bytes(fake_home / ".local" / "share" / "pal" / "soundfonts" /
                        "default.sf2",
                    valid_sf2);
    ext_write_bytes(abs_xdg / "pal" / "soundfonts" / "gm.sf2", valid_sf2);
    const std::string fake_home_u8 = util::path_to_utf8(fake_home);
    const std::string abs_xdg_u8 = util::path_to_utf8(abs_xdg);
    env_home.set(fake_home_u8.c_str());

    // Relative XDG_DATA_HOME is ignored per XDG Base Dir spec -> falls back to HOME
    env_xdg.set("relative/xdg_path");
    const auto home_res = resolve_soundfont_path({}, td.path / "empty_exe",
                                                 td.path / "empty_game", true);
    EXT_EQ(home_res.path.filename().string(), "default.sf2");

    // Absolute XDG_DATA_HOME takes precedence over HOME
    env_xdg.set(abs_xdg_u8.c_str());
    const auto xdg_res = resolve_soundfont_path({}, td.path / "empty_exe",
                                                td.path / "empty_game", true);
    EXT_EQ(xdg_res.path.filename().string(), "gm.sf2");

    // Empty XDG_DATA_HOME + PAL_NO_SYSTEM_SOUNDFONTS=1 yields empty candidates
    const std::string empty_xdg_u8 = util::path_to_utf8(td.path / "xdg_empty");
    env_xdg.set(empty_xdg_u8.c_str());
    const auto sys_none_res = resolve_soundfont_path(
        {}, td.path / "empty_exe", td.path / "empty_game", true);
    EXT_TRUE(sys_none_res.path.empty() && sys_none_res.candidates.empty());
#endif

    // None found when allow_system_paths == false
    const auto none_res = resolve_soundfont_path({}, td.path / "empty_exe",
                                                 td.path / "empty_game", false);
    EXT_TRUE(none_res.path.empty() && none_res.error.empty());
  }

  // 3. MixedAudio (non-mixer, NaN/Inf, OPL+MIDI), Chained INT 08h, Boot & int 0xFA
  {
    const auto valid_sf2 = build_minimal_test_sf2(true);
    auto shared_synth = std::shared_ptr<MidiEventSink>(
        TsfMidiSynth::create_from_memory(valid_sf2, MixedAudio::kSampleRate));
    EXT_TRUE(shared_synth != nullptr);

    // 3.0a Non-mixer MidiEventSink (WinMM-style renders_to_mixer()==false) +
    // silent fast path (!run_opl && !has_midi && !has_sfx) + sink replacement
    {
      MixedAudio nonmix_audio;
      auto rec_nonmix = std::make_shared<RecordingMidiSink>();
      nonmix_audio.attach_midi_synth(rec_nonmix);
      EXT_TRUE(nonmix_audio.midi_active());
      EXT_EQ(nonmix_audio.midi_backend_name(), "Rec");
      nonmix_audio.set_music_volume(65);
      EXT_EQ(rec_nonmix->last_vol, 65);
      nonmix_audio.set_output_enabled(false);
      EXT_TRUE(!rec_nonmix->last_realtime);
      nonmix_audio.set_output_enabled(true);
      EXT_TRUE(rec_nonmix->last_realtime);

      nonmix_audio.advance_seconds(0.020);
      EXT_EQ(nonmix_audio.peak_music_sample(), 0);
      std::vector<std::int16_t> zero_pcm(1024u * 2u, 123);
      const std::uint32_t pulled = nonmix_audio.pull_stereo_s16(zero_pcm.data(), 256u);
      EXT_TRUE(pulled > 0u);
      for (std::uint32_t i = 0; i < pulled * 2u; ++i) {
        EXT_EQ(zero_pcm[i], 0);
      }

      // Replacing active sink calls all_sound_off() on the old sink
      nonmix_audio.attach_midi_synth(shared_synth);
      EXT_EQ(rec_nonmix->all_offs, 1);
      nonmix_audio.attach_midi_synth(nullptr);
      EXT_TRUE(!nonmix_audio.midi_active());
    }

    // 3.0b NanInfMidiSink clamping (±4.0f pre-mix music peak, ±32767 output S16 clamp)
    {
      MixedAudio nan_audio;
      nan_audio.attach_midi_synth(std::make_shared<NanInfMidiSink>());
      nan_audio.advance_seconds(0.010);
      EXT_EQ(nan_audio.peak_music_sample(), 4 * 32767);
      EXT_EQ(nan_audio.peak_abs_sample(), 32768);
    }

    MixedAudio audio;
    EXT_TRUE(!audio.midi_active());
    EXT_TRUE(!audio.handles_port(0x0330u));
    EXT_TRUE(!audio.handles_port(0x0331u));
    EXT_EQ(audio.port_in8(0x0331u), 0xFFu);

    audio.attach_midi_synth(shared_synth);
    EXT_TRUE(audio.midi_active());
    EXT_EQ(audio.midi_backend_name(), "TinySoundFont");
    EXT_TRUE(audio.handles_port(0x0330u));
    EXT_TRUE(audio.handles_port(0x0331u));

    // Enter UART mode and trigger a MIDI chord + Sound Blaster DMA PCM + OPL2 FM
    std::vector<std::uint8_t> guest_ram(65536u, 0x80u);
    for (std::size_t i = 0; i < 256u; ++i) {
      guest_ram[0x1000u + i] = (i & 1u) ? 0xE0u : 0x20u;
    }
    audio.attach_guest_ram(guest_ram.data(), guest_ram.size());

    // Program an OPL2 FM voice so `opl_written_ == true` mixes alongside MIDI!
    auto opl_reg = [&](std::uint8_t reg, std::uint8_t val) {
      audio.port_out8(0x0388u, reg);
      audio.port_out8(0x0389u, val);
    };
    opl_reg(0x20u, 0x01u);
    opl_reg(0x40u, 0x10u);
    opl_reg(0x60u, 0xF0u);
    opl_reg(0x80u, 0x77u);
    opl_reg(0x23u, 0x01u);
    opl_reg(0x43u, 0x00u);
    opl_reg(0x63u, 0xF0u);
    opl_reg(0x83u, 0x77u);
    opl_reg(0xA0u, 0x98u);
    opl_reg(0xB0u, 0x31u);

    audio.port_out8(0x0331u, 0x3Fu);
    EXT_EQ(audio.port_in8(0x0330u), 0xFEu);
    audio.port_out8(0x0330u, 0x90u);
    audio.port_out8(0x0330u, 60u);
    audio.port_out8(0x0330u, 127u);

    // Program SB DSP + 8237 DMA Channel 1 at 0x1000 (128 bytes)
    audio.port_out8(0x0226u, 1u);
    audio.port_out8(0x0226u, 0u);
    EXT_EQ(audio.port_in8(0x022Au), 0xAAu);
    audio.port_out8(0x022Cu, 0xD1u);  // speaker on
    audio.port_out8(0x000Cu, 0u);     // clear flip-flop
    audio.port_out8(0x0083u, 0x00u);  // page 0
    audio.port_out8(0x0002u, 0x00u);  // addr lo = 0x1000
    audio.port_out8(0x0002u, 0x10u);  // addr hi
    audio.port_out8(0x0003u, 0x7Fu);  // count = 127 (128 bytes)
    audio.port_out8(0x0003u, 0x00u);
    audio.port_out8(0x000Bu, 0x49u);  // single read ch 1
    audio.port_out8(0x000Au, 0x01u);  // unmask ch 1
    audio.port_out8(0x022Cu, 0x14u);  // 8-bit single-cycle DMA
    audio.port_out8(0x022Cu, 0x7Fu);
    audio.port_out8(0x022Cu, 0x00u);

    audio.advance_seconds(0.025);
    EXT_TRUE(audio.peak_music_sample() > 1000);
    EXT_TRUE(audio.peak_sfx_sample() > 1000);
    EXT_TRUE(audio.buffered_frames() > 0u);
    std::vector<std::int16_t> out_pcm(2048u * 2u, 0);
    EXT_TRUE(audio.pull_stereo_s16(out_pcm.data(), 512u) > 0u);

    // Headless mode (`output_enabled == false`) still computes peak_music_sample()!
    audio.set_output_enabled(false);
    audio.reset_peak_samples();
    audio.advance_seconds(0.020);
    EXT_TRUE(audio.peak_music_sample() > 1000);

    // `--music-vol 0` silences OPL2 + MIDI completely
    audio.set_music_volume(0);
    audio.reset_peak_samples();
    audio.advance_seconds(0.020);
    EXT_EQ(audio.peak_music_sample(), 0);
    audio.set_music_volume(100);
    audio.reset_midi();
    EXT_EQ(audio.midi_event_count(), 0u);

    // CaseInsensitiveVfs SETUP.DAT override in Midi mode
    ExtTempDir vfs_td("pal_vfs_midi");
    CaseInsensitiveVfs vfs(vfs_td.path, vfs_td.path / "saves");
    vfs.ensure_audio_setup_override(MusicMode::Midi);
    std::vector<std::uint8_t> setup_bytes;
    EXT_TRUE(vfs.read_all_bytes("SETUP.DAT", setup_bytes));
    EXT_EQ(setup_bytes.size(), 20u);
    EXT_EQ(ext_read_le16(setup_bytes.data() + 8u), 3u);        // SB + General MIDI
    EXT_EQ(ext_read_le16(setup_bytes.data() + 10u), 1u);       // SB VOC
    EXT_EQ(ext_read_le16(setup_bytes.data() + 12u), 7u);       // IRQ 7
    EXT_EQ(ext_read_le16(setup_bytes.data() + 14u), 0x0220u);  // SB port
    EXT_EQ(ext_read_le16(setup_bytes.data() + 16u), 0x0330u);  // MPU-401 port

    // Test 3A-0: Chained MIDI INT 08h timer-hook anchoring (`2700:0100` -> `3100:14A3`),
    // `X86Machine` constructor `soundfont_path`, `INSTALL.EXE` SETUP.DAT preservation,
    // and `reset_for_boot()` silencing OPL2 + MIDI across reboots!
    {
      const auto gdir = vfs_td.path / "game_boot";
      const auto sdir = vfs_td.path / "saves_boot";
      std::filesystem::create_directories(gdir);
      std::filesystem::create_directories(sdir);
      ext_write_bytes(gdir / "IDLE.COM", std::vector<std::uint8_t>{0xEBu, 0xFEu});
      const std::vector<std::uint8_t> exit_com = {0xB8u, 0x00u, 0x4Cu, 0xCDu, 0x21u};
      ext_write_bytes(gdir / "INSTALL.EXE", exit_com);
      ext_write_bytes(gdir / "PAL!.EXE", exit_com);
      const auto disk_sf2 = vfs_td.path / "gm_test.sf2";
      ext_write_bytes(disk_sf2, valid_sf2);

      // Constructor loads valid `cfg.soundfont_path` -> SETUP.DAT flags=3, mpu=0x0330
      {
        MachineConfig sf_cfg;
        sf_cfg.game_dir = gdir;
        sf_cfg.save_dir = sdir;
        sf_cfg.music_mode = MusicMode::Midi;
        sf_cfg.soundfont_path = disk_sf2;
        X86Machine m_sf(sf_cfg);
        EXT_TRUE(m_sf.audio().midi_active());
        std::vector<std::uint8_t> sb;
        EXT_TRUE(m_sf.vfs().read_all_bytes("SETUP.DAT", sb));
        EXT_EQ(ext_read_le16(sb.data() + 8u), 3u);
        EXT_EQ(ext_read_le16(sb.data() + 16u), 0x0330u);
      }

      // Missing `cfg.soundfont_path` falls back SETUP.DAT to OPL2 (`flags=1, mpu=0`)
      {
        MachineConfig miss_cfg;
        miss_cfg.game_dir = gdir;
        miss_cfg.save_dir = sdir;
        miss_cfg.music_mode = MusicMode::Midi;
        miss_cfg.soundfont_path = vfs_td.path / "does_not_exist.sf2";
        X86Machine m_miss(miss_cfg);
        EXT_TRUE(!m_miss.audio().midi_active());
        std::vector<std::uint8_t> sb;
        EXT_TRUE(m_miss.vfs().read_all_bytes("SETUP.DAT", sb));
        EXT_EQ(ext_read_le16(sb.data() + 8u), 1u);
        EXT_EQ(ext_read_le16(sb.data() + 16u), 0u);
      }

      // `INSTALL.EXE` preserves custom SETUP.DAT in constructor & boot(), whereas
      // subsequent `boot("PAL!.EXE")` re-applies SETUP.DAT and `reset_for_boot()`!
      {
        std::vector<std::uint8_t> custom_setup(20u, 0u);
        ext_write_le16(custom_setup.data() + 8u, 9u);
        ext_write_bytes(sdir / "SETUP.DAT", custom_setup);

        MachineConfig inst_cfg;
        inst_cfg.game_dir = gdir;
        inst_cfg.save_dir = sdir;
        inst_cfg.exe_name = "INSTALL.EXE";
        inst_cfg.music_mode = MusicMode::Midi;
        inst_cfg.midi_synth = shared_synth;
        X86Machine m_inst(inst_cfg);
        std::vector<std::uint8_t> sb;
        EXT_TRUE(m_inst.vfs().read_all_bytes("SETUP.DAT", sb));
        EXT_EQ(ext_read_le16(sb.data() + 8u), 9u);
        EXT_TRUE(m_inst.boot("INSTALL.EXE"));
        EXT_TRUE(m_inst.vfs().read_all_bytes("SETUP.DAT", sb));
        EXT_EQ(ext_read_le16(sb.data() + 8u), 9u);
        m_inst.step_instructions(100u);
        EXT_TRUE(m_inst.exited());

        // Start an OPL2 voice and an MPU-401 MIDI note before rebooting into PAL!.EXE
        auto& ma = m_inst.audio();
        ma.port_out8(0x0388u, 0x20u); ma.port_out8(0x0389u, 0x01u);
        ma.port_out8(0x0388u, 0x43u); ma.port_out8(0x0389u, 0x00u);
        ma.port_out8(0x0388u, 0x60u); ma.port_out8(0x0389u, 0xF0u);
        ma.port_out8(0x0388u, 0x63u); ma.port_out8(0x0389u, 0xF0u);
        ma.port_out8(0x0388u, 0xA0u); ma.port_out8(0x0389u, 0x98u);
        ma.port_out8(0x0388u, 0xB0u); ma.port_out8(0x0389u, 0x31u);
        ma.port_out8(0x0331u, 0x3Fu);
        ma.port_out8(0x0330u, 0x90u);
        ma.port_out8(0x0330u, 60u);
        ma.port_out8(0x0330u, 120u);
        ma.reset_peak_samples();
        ma.advance_seconds(0.020);
        EXT_TRUE(ma.peak_music_sample() > 500);
        EXT_TRUE(ma.midi_event_count() > 0u);

        EXT_TRUE(m_inst.boot("PAL!.EXE"));
        EXT_TRUE(m_inst.vfs().read_all_bytes("SETUP.DAT", sb));
        EXT_EQ(ext_read_le16(sb.data() + 8u), 3u);
        EXT_EQ(ma.midi_event_count(), 0u);
        ma.reset_peak_samples();
        ma.advance_seconds(0.020);
        EXT_EQ(ma.peak_music_sample(), 0);
      }

      // Chained MIDI INT 08h wrapper (`IVT[0x08] = 2700:0100` chaining to `3100:14A3`):
      // Must anchor `pal_tick_seg_` to `0x3100`, NEVER corrupt `2700:1599..159C`,
      // yield `GuestYieldReason::Idle` at `3100:1438`, and advance `3100:1599/159B` at 4x!
      {
        MachineConfig chain_cfg;
        chain_cfg.game_dir = gdir;
        chain_cfg.save_dir = sdir;
        chain_cfg.exe_name = "IDLE.COM";
        X86Machine m_chain(chain_cfg);
        EXT_TRUE(m_chain.boot("IDLE.COM"));
        auto* cram = m_chain.guest_ram();

        constexpr std::uint16_t kMidiWrapSeg = 0x2700u;
        constexpr std::uint16_t kCoreTimerSeg = 0x3100u;
        const std::uint32_t wrap_base = static_cast<std::uint32_t>(kMidiWrapSeg) << 4;
        const std::uint32_t core_base = static_cast<std::uint32_t>(kCoreTimerSeg) << 4;

        // Put a false unaligned kPalDelaySpinSig before 0x3100 so the paragraph-alignment
        // scan loop steps past false hits cleanly!
        constexpr std::uint8_t kDelaySpin[] = {
            0x2Eu, 0x3Bu, 0x06u, 0x99u, 0x15u, 0x7Fu, 0xF9u, 0xEBu, 0xFEu,
        };
        constexpr std::uint8_t kWaitSpin[] = {
            0x2Eu, 0x3Bu, 0x0Eu, 0x99u, 0x15u, 0x77u, 0xF9u, 0xEBu, 0xFEu,
        };
        constexpr std::uint8_t kCoreIsr08[] = {
            0x50u,                              // push ax
            0x2Eu, 0xFFu, 0x06u, 0x99u, 0x15u,  // inc word ptr cs:[1599h]
            0x2Eu, 0xA1u, 0x9Bu, 0x15u,         // mov ax, cs:[159Bh]
            0x40u,                              // inc ax
            0x2Eu, 0xA3u, 0x9Bu, 0x15u,         // mov cs:[159Bh], ax
            0xB0u, 0x20u, 0xE6u, 0x20u,         // EOI
            0x58u, 0xCFu,                       // pop ax; iret
        };
        std::memcpy(cram + wrap_base + 0x1418u, kDelaySpin, 7u);  // unaligned false hit
        // Wrapper at 2700:0100: pushf; call far 3100:14A3; iret
        constexpr std::uint8_t kMidiWrapIsr[] = {
            0x9Cu, 0x9Au, 0xA3u, 0x14u, 0x00u, 0x31u, 0xCFu,
        };
        std::memcpy(cram + wrap_base + 0x0100u, kMidiWrapIsr, sizeof(kMidiWrapIsr));
        ext_write_le16(cram + wrap_base + 0x1599u, 0xDEADu);
        ext_write_le16(cram + wrap_base + 0x159Bu, 0xBEEFu);

        std::memcpy(cram + core_base + 0x1417u, kDelaySpin, sizeof(kDelaySpin));
        std::memcpy(cram + core_base + 0x1438u, kWaitSpin, sizeof(kWaitSpin));
        std::memcpy(cram + core_base + 0x14A3u, kCoreIsr08, sizeof(kCoreIsr08));
        ext_write_le16(cram + core_base + 0x1599u, 0u);
        ext_write_le16(cram + core_base + 0x159Bu, 0u);

        ext_write_le16(cram + 0x08u * 4u + 0u, 0x0100u);
        ext_write_le16(cram + 0x08u * 4u + 2u, kMidiWrapSeg);

        m_chain.video().reset_mode(0x13u, true);
        m_chain.run_frame(0.001, 0.001);
        EXT_TRUE(m_chain.pal_hooks_installed());

        // PAL_WaitFrame spin at 3100:1438 yields Idle immediately in interactive mode
        const std::uint16_t idle_cs = m_chain.emu()->x86.R_CS;
        const std::uint16_t idle_ip = m_chain.emu()->x86.R_IP;
        x86emu_set_seg_register(m_chain.emu(), m_chain.emu()->x86.R_CS_SEL,
                                kCoreTimerSeg);
        m_chain.emu()->x86.R_EIP = 0x1438u;
        m_chain.emu()->x86.R_CX = 5u;
        m_chain.emu()->x86.R_EFLG = F_ALWAYS_ON | FB_IF;
        m_chain.run_frame(0.001, 0.012);
        EXT_EQ(m_chain.last_frame_stats().yield_reason, GuestYieldReason::Idle);

        // 4x speed multiplier advances 3100:1599/159B by 4 per PIT IRQ while 2700:1599..159C stay intact!
        m_chain.set_deterministic(true);
        x86emu_set_seg_register(m_chain.emu(), m_chain.emu()->x86.R_CS_SEL,
                                idle_cs);
        m_chain.emu()->x86.R_EIP = idle_ip;
        m_chain.set_base_speed_multiplier(4);
        m_chain.run_frame(0.030, 0.005);
        m_chain.run_frame(0.030, 0.005);
        EXT_EQ(ext_read_le16(cram + core_base + 0x1599u), 4u);
        EXT_EQ(ext_read_le16(cram + core_base + 0x159Bu), 4u);
        EXT_EQ(ext_read_le16(cram + wrap_base + 0x1599u), 0xDEADu);
        EXT_EQ(ext_read_le16(cram + wrap_base + 0x159Bu), 0xBEEFu);
      }
    }

    // X86Machine SoftStar MPU401.DRV pitch-bend MSB restoration hook (`int 0xFA`)
    static constexpr std::uint8_t kBanner[50] = {
        'S',  'o', 'f', 't', 'S', 't', 'a', 'r', ' ', 'M', 'M', 'S', '-',
        'M',  'i', 'd', 'i', ' ', 'D', 'r', 'i', 'v', 'e', 'r', ' ', 'W',
        'r',  'i', 't', 'e', 'n', ' ', 'B', 'y', ' ', 'P', 'e', 'i', '-',
        'C',  'h', 'e', 'n', 'g', ' ', 'T', 'o', 'n', 'g', 0x1Au,
    };
    const std::uint8_t pb_sig[9] = {0xE8u, 0x84u, 0x00u, 0xACu, 0xE8u,
                                    0x80u, 0x00u, 0xACu, 0xC3u};

    // Test 3A: Non-matching banner, mismatched 0x0476 bytes, or high-CS bounds guard
    // are NEVER patched on `OUT 0x0331, 0x3F`.
    {
      MachineConfig cfg;
      cfg.music_mode = MusicMode::Midi;
      cfg.midi_synth = shared_synth;
      X86Machine m(cfg);
      auto* ram = m.guest_ram();
      const std::uint8_t out_3f_spin[] = {0xBAu, 0x31u, 0x03u, 0xB0u,
                                          0x3Fu, 0xEEu, 0xEBu, 0xFEu};

      // Wrong banner at 0x2200
      constexpr std::uint16_t kSeg = 0x2200u;
      const std::uint32_t base = static_cast<std::uint32_t>(kSeg) << 4;
      std::memcpy(ram + base + 0x0476u, pb_sig, sizeof(pb_sig));
      m.load_synthetic_code(kSeg, 0x0100u, out_3f_spin, kSeg, 0xFFFEu);
      m.step_instructions(50u);
      EXT_TRUE(!m.pal_mpu401_pb_hooked());
      EXT_EQ(ram[base + 0x047Du], 0xACu);

      // Valid banner at 0x2200, but mismatched bytes at 0x0476
      std::memcpy(ram + base, kBanner, sizeof(kBanner));
      ram[base + 0x0476u] = 0x90u;
      m.load_synthetic_code(kSeg, 0x0100u, out_3f_spin, kSeg, 0xFFFEu);
      m.step_instructions(50u);
      EXT_TRUE(!m.pal_mpu401_pb_hooked());

      // High segment `0x9FC0` (`0x9FC00 + 0x047F > 0xA0000` conventional RAM bound)
      m.load_synthetic_code(0x9FC0u, 0x0010u, out_3f_spin, kSeg, 0xFFFEu);
      m.step_instructions(50u);
      EXT_TRUE(!m.pal_mpu401_pb_hooked());
    }

    // Test 3B: Authentic SoftStar MPU401.DRV banner + 0x0476 signature patches
    // `0x047D` (`CD FA`), transmits full 14-bit pitch-bend values across DF=0,
    // DF=1, and `SP == 0xFFFF`, handles idempotent/reloaded `0x3F`, skips port
    // write when `CS:[0x0170] != 0x0331`, relocates cleanly to a new segment,
    // and ignores stray `INT 0xFA` from any non-driver `CS`!
    {
      auto rec_sink = std::make_shared<RecordingMidiSink>();
      MachineConfig cfg;
      cfg.music_mode = MusicMode::Midi;
      cfg.midi_synth = rec_sink;
      X86Machine m(cfg);
      auto* ram = m.guest_ram();
      constexpr std::uint16_t kSeg = 0x2400u;
      constexpr std::uint16_t kStackSeg = 0x3500u;
      const std::uint32_t base = static_cast<std::uint32_t>(kSeg) << 4;
      const std::uint32_t ss_base = static_cast<std::uint32_t>(kStackSeg) << 4;

      std::memcpy(ram + base, kBanner, sizeof(kBanner));
      ext_write_le16(ram + base + 0x0170u, 0x0331u);
      std::memcpy(ram + base + 0x0476u, pb_sig, sizeof(pb_sig));
      const std::uint8_t send_fn[] = {0x52u, 0xBAu, 0x30u, 0x03u,
                                      0xEEu, 0x5Au, 0xC3u};
      std::memcpy(ram + base + 0x04FDu, send_fn, sizeof(send_fn));

      // MIDI pitch-bend data buffers in segment kSeg:
      ram[base + 0x0600u] = 0x12u;
      ram[base + 0x0601u] = 0x55u;
      ram[base + 0x0611u] = 0x05u;
      ram[base + 0x0610u] = 0x20u;
      ram[base + 0x0620u] = 0x7Fu;
      ram[base + 0x0621u] = 0x7Fu;

      // Pre-stage wrapped return IP `0x0228` across `SS:0xFFFF` (lo) & `SS:0x0000` (hi)
      ram[ss_base + 0xFFFFu] = 0x28u;
      ram[ss_base + 0x0000u] = 0x02u;

      const std::uint8_t prog[] = {
          0x8Cu, 0xC8u, 0x8Eu, 0xD8u,                                      // 0x0200..0x0203: mov ax, cs; mov ds, ax
          0xBAu, 0x31u, 0x03u, 0xB0u, 0x3Fu, 0xEEu,                        // 0x0204..0x0209: out 0x331, 0x3F (hooks!)
          0xFCu, 0xBEu, 0x00u, 0x06u, 0xB0u, 0xE0u, 0xE8u, 0x63u, 0x02u,  // 0x020A..0x0212: call 0x0476 (DF=0)
          0xFDu, 0xBEu, 0x11u, 0x06u, 0xB0u, 0xE2u, 0xE8u, 0x5Au, 0x02u,  // 0x0213..0x021B: call 0x0476 (DF=1)
          0xFCu,                                                           // 0x021C: cld
          0xBCu, 0xFFu, 0xFFu, 0xBEu, 0x20u, 0x06u, 0xB0u, 0xE3u,          // 0x021D..0x0224: sp=0xFFFF, si=0x0620, al=0xE3
          0xE9u, 0x4Eu, 0x02u,                                             // 0x0225..0x0227: jmp 0x0476 -> ret to 0x0228
          0xBCu, 0x00u, 0x08u, 0xEBu, 0xFEu,                               // 0x0228..0x022C: sp=0x0800; jmp $
      };
      m.load_synthetic_code(kSeg, 0x0200u, prog, kStackSeg, 0x0800u);
      m.step_instructions(500u);

      EXT_TRUE(m.pal_mpu401_pb_hooked());
      EXT_EQ(m.audio().midi_pitch_bend_count(), 3u);
      EXT_EQ(rec_sink->events.size(), 3u);
      EXT_EQ(rec_sink->events[0].ch, 0u);
      EXT_EQ(rec_sink->events[0].u14,
             static_cast<std::uint16_t>(0x12u | (0x55u << 7)));
      EXT_EQ(rec_sink->events[1].ch, 2u);
      EXT_EQ(rec_sink->events[1].u14,
             static_cast<std::uint16_t>(0x05u | (0x20u << 7)));
      EXT_EQ(rec_sink->events[2].ch, 3u);
      EXT_EQ(rec_sink->events[2].u14, 16383u);

      // Idempotent re-OUT 0x3F while `CD FA` is already patched + `CS:[0x0170] = 0` guard
      ext_write_le16(ram + base + 0x0170u, 0x0000u);
      const std::uint8_t reout_and_skip_port[] = {
          0xBAu, 0x31u, 0x03u, 0xB0u, 0x3Fu, 0xEEu,                        // out 0x331, 0x3F (already_patched)
          0xFCu, 0xBEu, 0x00u, 0x06u, 0xB0u, 0xE4u, 0xE8u, 0x67u, 0x01u,  // 0x0306..0x030E -> call 0x0476 (0476-030F=0167)
          0xEBu, 0xFEu,
      };
      m.load_synthetic_code(kSeg, 0x0300u, reout_and_skip_port, kStackSeg, 0x0800u);
      m.step_instructions(200u);
      // Because CS:[0x0170] != 0x0331, MSB was NOT sent, leaving pitch bend incomplete (count still 3)
      EXT_EQ(m.audio().midi_pitch_bend_count(), 3u);

      // Overwrite 0x047D back to `AC C3` (simulating driver reload in same seg), restore 0x0170,
      // and re-send `OUT 0x0331, 0x3F` -> re-patches `CD FA`!
      ram[base + 0x047Du] = 0xACu;
      ram[base + 0x047Eu] = 0xC3u;
      ext_write_le16(ram + base + 0x0170u, 0x0331u);
      const std::uint8_t reload_same_seg[] = {
          0xBAu, 0x31u, 0x03u, 0xB0u, 0x3Fu, 0xEEu,
          0xFCu, 0xBEu, 0x00u, 0x06u, 0xB0u, 0xE5u, 0xE8u, 0x67u, 0x01u,
          0xEBu, 0xFEu,
      };
      m.load_synthetic_code(kSeg, 0x0300u, reload_same_seg, kStackSeg, 0x0800u);
      m.step_instructions(200u);
      EXT_EQ(ram[base + 0x047Du], 0xCDu);
      EXT_EQ(ram[base + 0x047Eu], 0xFAu);
      EXT_EQ(m.audio().midi_pitch_bend_count(), 4u);

      // Relocate driver to new segment `0x2800` -> `pal_mpu401_drv_seg_` updates to `0x2800`,
      // and executing `INT 0xFA` from old `0x2400` vectors cleanly through `IVT[0xFA]`!
      constexpr std::uint16_t kNewSeg = 0x2800u;
      const std::uint32_t new_base = static_cast<std::uint32_t>(kNewSeg) << 4;
      std::memcpy(ram + new_base, kBanner, sizeof(kBanner));
      ext_write_le16(ram + new_base + 0x0170u, 0x0331u);
      std::memcpy(ram + new_base + 0x0476u, pb_sig, sizeof(pb_sig));
      std::memcpy(ram + new_base + 0x04FDu, send_fn, sizeof(send_fn));
      const std::uint8_t hook_new_seg[] = {
          0xBAu, 0x31u, 0x03u, 0xB0u, 0x3Fu, 0xEEu, 0xEBu, 0xFEu,
      };
      m.load_synthetic_code(kNewSeg, 0x0100u, hook_new_seg, kStackSeg, 0x0800u);
      m.step_instructions(50u);
      EXT_EQ(ram[new_base + 0x047Du], 0xCDu);

      // Install guest IVT[0xFA] handler at 2400:0550 (`inc byte ptr cs:[0560h]; iret`)
      const std::uint8_t ivt_fa_isr[] = {0x2Eu, 0xFEu, 0x06u, 0x60u, 0x05u, 0xCFu};
      std::memcpy(ram + base + 0x0550u, ivt_fa_isr, sizeof(ivt_fa_isr));
      ram[base + 0x0560u] = 0u;
      ext_write_le16(ram + 0xFAu * 4u + 0u, 0x0550u);
      ext_write_le16(ram + 0xFAu * 4u + 2u, kSeg);
      const std::uint8_t call_stray_fa[] = {0xCDu, 0xFAu, 0xEBu, 0xFEu};
      m.load_synthetic_code(kSeg, 0x0350u, call_stray_fa, kStackSeg, 0x0800u);
      m.step_instructions(50u);
      EXT_EQ(ram[base + 0x0560u], 1u);
      EXT_EQ(m.audio().midi_pitch_bend_count(), 4u);
    }
  }

  // 4. Runtime CLI `--music` / `--soundfont` parsing, fallback & `[pal-stats]`
  {
    ParsedRuntimeCli parsed;
    std::ostringstream out, err;
    EXT_EQ(parse_runtime_cli({"pal-linux"}, "pal-linux", parsed, out, err), 0);
    EXT_EQ(parsed.opts.music_mode, MusicMode::Opl);

    EXT_EQ(parse_runtime_cli({"pal-linux", "--music", "midi"}, "pal-linux",
                             parsed, out, err),
           0);
    EXT_EQ(parsed.opts.music_mode, MusicMode::Midi);

    // `--soundfont` implies `--music midi` unless `--music` was explicitly set
    EXT_EQ(parse_runtime_cli({"pal-linux", "--soundfont", "gm.sf2"},
                             "pal-linux", parsed, out, err),
           0);
    EXT_EQ(parsed.opts.music_mode, MusicMode::Midi);

    EXT_EQ(parse_runtime_cli({"pal-linux", "--music", "opl", "--soundfont",
                              "gm.sf2"},
                             "pal-linux", parsed, out, err),
           0);
    EXT_EQ(parsed.opts.music_mode, MusicMode::Opl);

    EXT_EQ(parse_runtime_cli({"pal-linux", "--music=bogus"}, "pal-linux",
                             parsed, out, err),
           2);
    EXT_EQ(parse_runtime_cli({"pal-linux", "--music", ""}, "pal-linux",
                             parsed, out, err),
           2);
    EXT_EQ(parse_runtime_cli({"pal-linux", "--soundfont"}, "pal-linux",
                             parsed, out, err),
           2);
    EXT_EQ(parse_runtime_cli({"pal-linux", "--soundfont="}, "pal-linux",
                             parsed, out, err),
           2);

    ExtTempDir td("pal_cli_midi");
    const auto valid_sf2 = build_minimal_test_sf2(true);
    const std::vector<std::uint8_t> corrupt_sf2 = {'B', 'A', 'D', '_', 'S', 'F', '2'};
    const auto exe_dir = td.path / "bin";
    const auto gdir = td.path / "game";
    const auto explicit_sf2 = td.path / "explicit_gm.sf2";
    ext_write_bytes(explicit_sf2, valid_sf2);
    // Tiny DOS .COM that switches MPU-401 into UART mode, plays C4, and spins until `quit`
    const std::vector<std::uint8_t> midi_com = {
        0xBAu, 0x31u, 0x03u, 0xB0u, 0x3Fu, 0xEEu,  // out 0x331, 0x3F
        0xBAu, 0x30u, 0x03u,
        0xB0u, 0x90u, 0xEEu,                       // Note On ch 0
        0xB0u, 0x3Cu, 0xEEu,                       // key 60
        0xB0u, 0x7Fu, 0xEEu,                       // vel 127
        0xEBu, 0xFEu,                              // jmp $ (stays alive for `stats;quit`)
    };
    ext_write_bytes(gdir / "PAL!.EXE", midi_com);

    struct ScopedCliEnv {
      const char* key;
      bool had = false;
      std::string prev;
      explicit ScopedCliEnv(const char* k, const char* val) : key(k) {
        if (const char* p = std::getenv(k)) {
          had = true;
          prev = p;
        }
        set(val);
      }
      void set(const char* v) const {
#ifdef _WIN32
        _putenv_s(key, v ? v : "");
#else
        if (v != nullptr) setenv(key, v, 1);
        else unsetenv(key);
#endif
      }
      ~ScopedCliEnv() { set(had ? prev.c_str() : nullptr); }
    };
    ScopedCliEnv env_vdrv("SDL_VIDEODRIVER", "dummy");
    ScopedCliEnv env_adrv("SDL_AUDIODRIVER", "dummy");
    ScopedCliEnv env_sf("PAL_SOUNDFONT", nullptr);
    ScopedCliEnv env_nosys("PAL_NO_SYSTEM_SOUNDFONTS", "1");
    const std::string empty_xdg_u8 = util::path_to_utf8(td.path / "empty_xdg");
    ScopedCliEnv env_xdg("XDG_DATA_HOME", empty_xdg_u8.c_str());

    // 4A. Explicit valid `--soundfont <FILE.sf2>` + headless `stats` telemetry
    {
      std::ostringstream stats_cout;
      struct RedirectCout {
        std::streambuf* old;
        explicit RedirectCout(std::streambuf* nb) : old(std::cout.rdbuf(nb)) {}
        ~RedirectCout() { std::cout.rdbuf(old); }
      } redir(stats_cout.rdbuf());

      out.str("");
      err.str("");
      EXT_EQ(run_runtime_cli(
                 {"pal-linux", "--soundfont", util::path_to_utf8(explicit_sf2),
                  "--game-dir", util::path_to_utf8(gdir), "--headless-script",
                  "frames:2;stats;quit"},
                 "pal-linux", exe_dir / "pal-linux", out, err, false),
             0);
      EXT_TRUE(out.str().find("[pal-midi] backend=TinySoundFont soundfont=explicit_gm.sf2") !=
               std::string::npos);
      EXT_TRUE(stats_cout.str().find("midi_backend=TinySoundFont") !=
               std::string::npos);
      EXT_TRUE(stats_cout.str().find("midi_notes=1") != std::string::npos);
      EXT_TRUE(stats_cout.str().find("midi_pb=0") != std::string::npos);
    }

    // 4B. Explicit missing & explicit corrupt `--soundfont` both fail fast with rc=1
    out.str("");
    err.str("");
    EXT_EQ(run_runtime_cli(
               {"pal-linux", "--game-dir", util::path_to_utf8(gdir),
                "--soundfont", util::path_to_utf8(td.path / "nonexistent.sf2"),
                "--headless-script", "quit"},
               "pal-linux", exe_dir / "pal-linux", out, err, false),
           1);
    EXT_TRUE(err.str().find("SoundFont") != std::string::npos);

    const auto bad_explicit_sf2 = td.path / "corrupt_explicit.sf2";
    ext_write_bytes(bad_explicit_sf2, corrupt_sf2);
    out.str("");
    err.str("");
    EXT_EQ(run_runtime_cli(
               {"pal-linux", "--game-dir", util::path_to_utf8(gdir),
                "--soundfont", util::path_to_utf8(bad_explicit_sf2),
                "--headless-script", "quit"},
               "pal-linux", exe_dir / "pal-linux", out, err, false),
           1);
    EXT_TRUE(err.str().find("Invalid or unsupported SoundFont") !=
             std::string::npos);

    // 4C. Auto-discovery warns on invalid PAL_SOUNDFONT AND skips corrupt first
    // candidate (`bin/soundfont.sf2`) to load valid `game/SOUNDFONTS/GM.SF2`!
    const std::string bad_env_sf_u8 =
        util::path_to_utf8(td.path / "missing_pal_soundfont.sf2");
    env_sf.set(bad_env_sf_u8.c_str());
    ext_write_bytes(exe_dir / "soundfont.sf2", corrupt_sf2);
    ext_write_bytes(gdir / "SOUNDFONTS" / "GM.SF2", valid_sf2);
    out.str("");
    err.str("");
    EXT_EQ(run_runtime_cli(
               {"pal-linux", "--music", "midi", "--game-dir",
                util::path_to_utf8(gdir), "--headless-script", "frames:2;quit"},
               "pal-linux", exe_dir / "pal-linux", out, err, false),
           0);
    EXT_TRUE(err.str().find("[pal-midi] warning: PAL_SOUNDFONT") !=
             std::string::npos);
    EXT_TRUE(err.str().find("[pal-midi] warning: Invalid or unsupported SoundFont") !=
             std::string::npos);
    EXT_TRUE(out.str().find("[pal-midi] backend=TinySoundFont soundfont=GM.SF2") !=
             std::string::npos);
    env_sf.set(nullptr);

    // 4D. Zero-SoundFont auto-discovery falls back cleanly to OPL2 FM (`rc == 0`)
    const auto gdir_opl = td.path / "game_no_sf";
    ext_write_bytes(gdir_opl / "PAL!.EXE", midi_com);
    out.str("");
    err.str("");
    EXT_EQ(run_runtime_cli(
               {"pal-linux", "--music", "midi", "--game-dir",
                util::path_to_utf8(gdir_opl), "--headless-script",
                "frames:1;quit"},
               "pal-linux", td.path / "empty_bin" / "pal-linux", out, err,
               false),
           0);
    EXT_TRUE(out.str().find("[pal-midi]") == std::string::npos);
    EXT_TRUE(err.str().find("No .sf2 SoundFont found; falling back to OPL2 FM music") !=
             std::string::npos);

    // 4E. Interactive dummy-SDL `--renderer gpu --soundfont` session (no `--headless-script`):
    // Exercises OpenGL->SDL fallback, `init_sdl()` (`start_paused=true`),
    // `run_interactive()` unpausing SDL audio after `boot()`, concurrent
    // `emu_thread_` + `sdl_audio_callback`, and `shutdown_sdl()` (`reset_midi()`).
    {
      const auto gdir_inter = td.path / "game_interactive";
      const auto sdir_inter = td.path / "saves_interactive";
      const std::vector<std::uint8_t> inter_com = {
          0xB8u, 0x13u, 0x00u, 0xCDu, 0x10u,         // Mode 13h
          0xBAu, 0x31u, 0x03u, 0xB0u, 0x3Fu, 0xEEu,  // MPU-401 UART
          0xBAu, 0x30u, 0x03u,
          0xB0u, 0x90u, 0xEEu, 0xB0u, 0x3Cu, 0xEEu, 0xB0u, 0x7Fu, 0xEEu,
          0xB9u, 0xFFu, 0xFFu, 0xE2u, 0xFEu,         // spin ~260k instrs (~2 frames)
          0xB9u, 0xFFu, 0xFFu, 0xE2u, 0xFEu,
          0xB9u, 0xFFu, 0xFFu, 0xE2u, 0xFEu,
          0xB9u, 0xFFu, 0xFFu, 0xE2u, 0xFEu,
          0xB8u, 0x00u, 0x4Cu, 0xCDu, 0x21u,         // exit 0
      };
      ext_write_bytes(gdir_inter / "PAL!.EXE", inter_com);
      std::ostringstream inter_cout, inter_cerr;
      struct RedirectStdStreams {
        std::streambuf* old_out;
        std::streambuf* old_err;
        RedirectStdStreams(std::streambuf* no, std::streambuf* ne)
            : old_out(std::cout.rdbuf(no)), old_err(std::cerr.rdbuf(ne)) {}
        ~RedirectStdStreams() {
          std::cout.rdbuf(old_out);
          std::cerr.rdbuf(old_err);
        }
      } redir(inter_cout.rdbuf(), inter_cerr.rdbuf());

      out.str("");
      err.str("");
      EXT_EQ(run_runtime_cli(
                 {"pal-linux", "--renderer", "gpu", "--soundfont",
                  util::path_to_utf8(explicit_sf2), "--game-dir",
                  util::path_to_utf8(gdir_inter), "--save-dir",
                  util::path_to_utf8(sdir_inter)},
                 "pal-linux", exe_dir / "pal-linux", out, err, false),
             0);
      EXT_TRUE(out.str().find("[pal-midi] backend=TinySoundFont") !=
               std::string::npos);
    }
  }
}

void test_branching_endings() {
  using namespace pal;

  // 1. Mode parsing & canonical string names (all aliases + case-insensitivity)
  {
    EndingsMode m = EndingsMode::Branching;
    EXT_TRUE(parse_endings_mode("canonical", m) && m == EndingsMode::Canonical);
    EXT_TRUE(parse_endings_mode("ORIGINAL", m) && m == EndingsMode::Canonical);
    EXT_TRUE(parse_endings_mode("1995", m) && m == EndingsMode::Canonical);
    EXT_TRUE(parse_endings_mode("default", m) && m == EndingsMode::Canonical);
    EXT_TRUE(parse_endings_mode("branching", m) && m == EndingsMode::Branching);
    EXT_TRUE(parse_endings_mode("BRANCH", m) && m == EndingsMode::Branching);
    EXT_TRUE(parse_endings_mode("all", m) && m == EndingsMode::Branching);
    EXT_TRUE(parse_endings_mode("golden", m) && m == EndingsMode::Golden);
    EXT_TRUE(parse_endings_mode("Reunion", m) && m == EndingsMode::Golden);
    EXT_TRUE(parse_endings_mode("true", m) && m == EndingsMode::Golden);
    EXT_TRUE(parse_endings_mode("linger", m) && m == EndingsMode::Linger);
    EXT_TRUE(parse_endings_mode("Ling", m) && m == EndingsMode::Linger);
    EXT_TRUE(parse_endings_mode("yueru", m) && m == EndingsMode::Yueru);
    EXT_TRUE(parse_endings_mode("Anu", m) && m == EndingsMode::Anu);
    EXT_TRUE(!parse_endings_mode("", m));
    EXT_EQ(m, EndingsMode::Anu);
    EXT_TRUE(!parse_endings_mode("secret", m));
    EXT_EQ(m, EndingsMode::Anu);
    EXT_TRUE(!parse_endings_mode("canonical_too_long_for_stack_buf", m));
    EXT_EQ(m, EndingsMode::Anu);

    EXT_EQ(std::string(endings_mode_name(EndingsMode::Canonical)), "canonical");
    EXT_EQ(std::string(endings_mode_name(EndingsMode::Branching)), "branching");
    EXT_EQ(std::string(endings_mode_name(EndingsMode::Golden)), "golden");
    EXT_EQ(std::string(endings_mode_name(EndingsMode::Linger)), "linger");
    EXT_EQ(std::string(endings_mode_name(EndingsMode::Yueru)), "yueru");
    EXT_EQ(std::string(endings_mode_name(EndingsMode::Anu)), "anu");
    EXT_EQ(std::string(endings_mode_name(static_cast<EndingsMode>(99))),
           "canonical");
  }

  // 2. UTF-8 -> Big5 encoder & WOR16.ASC glyph validation
  {
    std::vector<std::uint8_t> out_big5 = {0x99u};
    std::string err;
    EXT_TRUE(encode_endings_big5("", {}, out_big5, &err));
    EXT_TRUE(out_big5.empty());

    EXT_TRUE(encode_endings_big5("A1\xE6\x9D\x8E\xE9\x80\x8D\xE9\x81\x99", {},
                                 out_big5, &err));
    // "A1" + 李(A7 F5) 逍(B3 70) 遙(BB BB)
    EXT_EQ(out_big5.size(), 8u);
    EXT_EQ(out_big5[0], static_cast<std::uint8_t>('A'));
    EXT_EQ(out_big5[1], static_cast<std::uint8_t>('1'));
    EXT_EQ(out_big5[2], 0xA7u);
    EXT_EQ(out_big5[3], 0xF5u);
    EXT_EQ(out_big5[4], 0xB3u);
    EXT_EQ(out_big5[5], 0x70u);
    EXT_EQ(out_big5[6], 0xBBu);
    EXT_EQ(out_big5[7], 0xBBu);

    // Passing WOR16.ASC subset containing only 李(A7 F5) accepts 李 and rejects 逍.
    const std::array<std::uint8_t, 2> mini_wor16 = {0xA7u, 0xF5u};
    EXT_TRUE(encode_endings_big5("\xE6\x9D\x8E", mini_wor16, out_big5, &err));
    err.clear();
    EXT_TRUE(!encode_endings_big5("\xE9\x80\x8D", mini_wor16, out_big5, &err));
    EXT_TRUE(err.find("WOR16.ASC") != std::string::npos);
    EXT_TRUE(!encode_endings_big5("\xE9\x80\x8D", mini_wor16, out_big5, nullptr));

    // Odd-length WOR16.ASC (1 byte or 3 bytes) is rejected cleanly (never silently skipped).
    const std::array<std::uint8_t, 1> odd1_wor16 = {0xA7u};
    const std::array<std::uint8_t, 3> odd3_wor16 = {0xA7u, 0xF5u, 0xB3u};
    out_big5 = {0x42u};
    err.clear();
    EXT_TRUE(!encode_endings_big5("\xE6\x9D\x8E", odd1_wor16, out_big5, &err));
    EXT_TRUE(out_big5.empty());
    EXT_TRUE(err.find("WOR16.ASC") != std::string::npos);
    err.clear();
    EXT_TRUE(!encode_endings_big5("\xE6\x9D\x8E", odd3_wor16, out_big5, &err));
    EXT_TRUE(err.find("odd") != std::string::npos);
    EXT_TRUE(!encode_endings_big5("\xE6\x9D\x8E", odd1_wor16, out_big5, nullptr));

    // Unsupported non-ASCII codepoints (2-byte Latin-1, 3-byte missing CJK, 4-byte emoji)
    for (std::string_view bad_cp : {
             std::string_view("\xC3\xA9"),        // U+00E9
             std::string_view("\xE8\xA9\x94"),    // 詔 (absent from WOR16.ASC)
             std::string_view("\xF0\x9F\x98\x80") // U+1F600
         }) {
      err.clear();
      EXT_TRUE(!encode_endings_big5(bad_cp, {}, out_big5, &err));
      EXT_TRUE(err.find("Unsupported") != std::string::npos);
      EXT_TRUE(!encode_endings_big5(bad_cp, {}, out_big5, nullptr));
    }

    // Malformed, overlong, surrogate, and out-of-range UTF-8 byte sequences
    for (std::string_view bad_utf8 : {
             std::string_view("\x80"),                // stray continuation
             std::string_view("\xC2"),                // truncated 2-byte
             std::string_view("\xC2\x20"),            // bad 2-byte b1
             std::string_view("\xC0\xAF"),            // overlong 2-byte '/'
             std::string_view("\xC1\xBF"),            // overlong 2-byte U+007F
             std::string_view("\xE4\xB8"),            // truncated 3-byte
             std::string_view("\xE4\x20\x80"),        // bad 3-byte b1
             std::string_view("\xE4\xB8\x20"),        // bad 3-byte b2
             std::string_view("\xE0\x80\x80"),        // overlong 3-byte U+0000
             std::string_view("\xE0\x9F\xBF"),        // overlong 3-byte U+07FF
             std::string_view("\xED\xA0\x80"),        // UTF-16 surrogate U+D800
             std::string_view("\xED\xBF\xBF"),        // UTF-16 surrogate U+DFFF
             std::string_view("\xF0\x90\x80"),        // truncated 4-byte
             std::string_view("\xF0\x20\x80\x80"),    // bad 4-byte b1
             std::string_view("\xF0\x90\x20\x80"),    // bad 4-byte b2
             std::string_view("\xF0\x90\x80\x20"),    // bad 4-byte b3
             std::string_view("\xF0\x80\x80\x80"),    // overlong 4-byte U+0000
             std::string_view("\xF0\x8F\xBF\xBF"),    // overlong 4-byte U+FFFF
             std::string_view("\xF4\x90\x80\x80"),    // > U+10FFFF (U+110000)
             std::string_view("\xF7\xBF\xBF\xBF"),    // > U+10FFFF
             std::string_view("\xF8\x80\x80\x80"),    // invalid 5-byte lead
         }) {
      err.clear();
      EXT_TRUE(!encode_endings_big5(bad_utf8, {}, out_big5, &err));
      EXT_TRUE(err.find("Invalid UTF-8") != std::string::npos);
      EXT_TRUE(!encode_endings_big5(bad_utf8, {}, out_big5, nullptr));
    }
  }

  // Helper to synthesize a valid 5-chunk SSS.MKF + M.MSG with all 1995 DOS PAL
  // anchors and realistic default script count (`0xA534` so `0x97B2..0x98B4`
  // Yueru equip scripts are in bounds).
  auto make_synthetic_sss_and_msg =
      [](std::uint32_t script_count = 0xA534u,
         std::uint32_t msg_count = 0x2A00u,
         bool odd_msg_tail = false) {
        const std::uint32_t m_msg_bytes =
            msg_count * 2u + (odd_msg_tail ? 1u : 0u);
        std::vector<std::uint8_t> m_msg(m_msg_bytes, 0x20u);
        for (std::size_t i = 0; i < m_msg.size(); ++i) {
          m_msg[i] = static_cast<std::uint8_t>(0x21u + (i % 63u));
        }
        const std::uint32_t chunk0_size = 32u;
        const std::uint32_t chunk1_size = 8u;
        const std::uint32_t chunk2_size = 12u;
        const std::uint32_t chunk3_size = (msg_count + 1u) * 4u;
        const std::uint32_t chunk4_size = script_count * 8u;
        const std::array<std::uint32_t, 6> offs = {
            24u,
            24u + chunk0_size,
            24u + chunk0_size + chunk1_size,
            24u + chunk0_size + chunk1_size + chunk2_size,
            24u + chunk0_size + chunk1_size + chunk2_size + chunk3_size,
            24u + chunk0_size + chunk1_size + chunk2_size + chunk3_size +
                chunk4_size,
        };
        std::vector<std::uint8_t> sss(offs[5], 0u);
        for (std::size_t i = 0; i < offs.size(); ++i) {
          ext_write_le32(sss.data() + i * 4u, offs[i]);
        }
        // Populate distinctive non-zero Chunk 0..2 payloads to verify preservation.
        for (std::uint32_t p = offs[0]; p < offs[3]; ++p) {
          sss[p] = static_cast<std::uint8_t>((p * 17u + 3u) & 0xFFu);
        }
        for (std::uint32_t i = 0; i < msg_count; ++i) {
          ext_write_le32(sss.data() + offs[3] + i * 4u, i * 2u);
        }
        ext_write_le32(sss.data() + offs[3] + msg_count * 4u, m_msg_bytes);
        auto set_inst = [&](std::uint16_t idx, std::uint16_t op,
                            std::uint16_t a, std::uint16_t b, std::uint16_t c) {
          std::uint8_t* p = sss.data() + offs[4] + static_cast<std::size_t>(idx) * 8u;
          ext_write_le16(p + 0u, op);
          ext_write_le16(p + 2u, a);
          ext_write_le16(p + 4u, b);
          ext_write_le16(p + 6u, c);
        };
        if (script_count > 0x803Cu) {
          set_inst(0x1000u, 0x0011u, 1u, 2u, 3u);        // Non-anchor sentinel
          set_inst(0x1123u, 0x0005u, 0u, 0u, 0u);        // ClearDialog anchor
          set_inst(0x1124u, 0x0043u, 0x001Au, 3u, 0u);   // PlayMusic anchor
          set_inst(0x1137u, 0x008Bu, 8u, 0u, 0u);        // Gallery SetPalette(8)
          set_inst(0x1144u, 0x0077u, 1u, 0u, 0u);        // Credits FadeOutMusic(1)
          set_inst(0x8038u, 0x0009u, 5u, 0u, 0u);        // Non-anchor sentinel
          set_inst(0x8039u, 0x003Du, 0x0052u, 0u, 0u);   // Saint Aunt DialogLower
          set_inst(0x803Au, 0xFFFFu, 0x29A4u, 0u, 0u);   // Saint Aunt speaker
          set_inst(0x803Bu, 0xFFFFu, 0x29A5u, 0u, 0u);   // Saint Aunt turn-in
          set_inst(0x803Cu, 0x0020u, 0x0098u, 36u, 0u);  // RemoveItem 36 worms
        }
        if (script_count > 0x98B4u) {
          for (std::uint16_t eq : {0x97B2u, 0x9814u, 0x97EDu, 0x98B4u, 0x984Au,
                                   0x9866u}) {
            set_inst(eq, 0x0018u, 0x000Bu, 0x00CEu, 0u);
          }
        }
        return std::make_pair(std::move(sss), std::move(m_msg));
      };

  const auto [base_sss, base_msg] = make_synthetic_sss_and_msg();

  // Build a populated WOR16.ASC covering every double-byte Big5 glyph emitted
  // across Branching mode so all 5 modes are verified with non-empty WOR16.ASC.
  std::vector<std::uint8_t> populated_wor16;
  {
    PatchedEndingsArchives probe;
    std::string err;
    EXT_TRUE(build_endings_archive_overrides(EndingsMode::Branching, base_sss,
                                             base_msg, {}, probe, &err));
    std::unordered_set<std::uint16_t> seen;
    for (std::size_t i = base_msg.size(); i + 1u < probe.m_msg.size();) {
      if (probe.m_msg[i] >= 0x80u) {
        const std::uint16_t code = static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(probe.m_msg[i]) << 8) |
            static_cast<std::uint16_t>(probe.m_msg[i + 1u]));
        if (seen.insert(code).second) {
          populated_wor16.push_back(probe.m_msg[i]);
          populated_wor16.push_back(probe.m_msg[i + 1u]);
        }
        i += 2u;
      } else {
        ++i;
      }
    }
    EXT_TRUE(seen.size() >= 300u);
    // Removing a single required glyph from populated_wor16 must fail validation.
    std::vector<std::uint8_t> minus_one(populated_wor16.begin() + 2,
                                        populated_wor16.end());
    PatchedEndingsArchives fail_probe;
    EXT_TRUE(!build_endings_archive_overrides(EndingsMode::Branching, base_sss,
                                              base_msg, minus_one, fail_probe,
                                              &err));
    EXT_TRUE(err.find("WOR16.ASC") != std::string::npos);
  }

  // 3. Structural + semantic bytecode graph validation across all 5 non-canonical modes
  for (EndingsMode mode : {EndingsMode::Branching, EndingsMode::Golden,
                           EndingsMode::Linger, EndingsMode::Yueru,
                           EndingsMode::Anu}) {
    PatchedEndingsArchives patched;
    std::string err;
    EXT_TRUE(build_endings_archive_overrides(mode, base_sss, base_msg,
                                             populated_wor16, patched, &err));
    EXT_TRUE(err.empty());
    EXT_TRUE(patched.added_messages >= 15u);
    EXT_TRUE(patched.added_scripts >= 60u);
    if (mode == EndingsMode::Branching) {
      EXT_TRUE(patched.added_messages > 80u);
      EXT_TRUE(patched.added_scripts > 300u);
    }
    EXT_TRUE(patched.chunk3_bytes > 0u && patched.chunk4_bytes > 0u);
    EXT_EQ((patched.m_msg.size() & 1u), 0u);

    std::array<std::uint32_t, 6> boffs{}, poffs{};
    for (std::size_t i = 0; i < 6u; ++i) {
      boffs[i] = ext_read_le32(base_sss.data() + i * 4u);
      poffs[i] = ext_read_le32(patched.sss_mkf.data() + i * 4u);
    }
    EXT_EQ(poffs[0], 24u);
    EXT_EQ(poffs[1], boffs[1]);
    EXT_EQ(poffs[2], boffs[2]);
    EXT_EQ(poffs[3], boffs[3]);
    EXT_EQ(poffs[5], static_cast<std::uint32_t>(patched.sss_mkf.size()));

    // Bit-for-bit preservation of Chunks 0..2, base msg_offsets, and base M.MSG.
    EXT_EQ(std::memcmp(base_sss.data() + boffs[0],
                       patched.sss_mkf.data() + poffs[0], boffs[3] - boffs[0]),
           0);
    EXT_EQ(std::memcmp(base_sss.data() + boffs[3],
                       patched.sss_mkf.data() + poffs[3], boffs[4] - boffs[3]),
           0);
    EXT_EQ(std::memcmp(base_msg.data(), patched.m_msg.data(), base_msg.size()),
           0);

    const std::uint32_t c3_bytes = poffs[4] - poffs[3];
    const std::uint32_t c4_bytes = poffs[5] - poffs[4];
    EXT_EQ(c3_bytes % 4u, 0u);
    EXT_EQ(c4_bytes % 8u, 0u);
    // Even-byte XMS AH=0Bh alignment guarantee:
    EXT_EQ(c3_bytes & 1u, 0u);
    EXT_EQ(c4_bytes & 1u, 0u);

    const std::uint32_t base_scripts = (boffs[5] - boffs[4]) / 8u;
    const std::uint32_t total_msgs = (c3_bytes / 4u) - 1u;
    const std::uint32_t total_scripts = c4_bytes / 8u;

    struct Inst {
      std::uint16_t op, a, b, c;
    };
    auto get_inst = [&](std::uint32_t idx) -> Inst {
      const std::uint8_t* p =
          patched.sss_mkf.data() + poffs[4] + static_cast<std::size_t>(idx) * 8u;
      return Inst{ext_read_le16(p), ext_read_le16(p + 2u),
                  ext_read_le16(p + 4u), ext_read_le16(p + 6u)};
    };

    // Every base script except 0x1123 (and 0x8039 in Branching) stays bit-identical.
    for (std::uint32_t si = 0u; si < base_scripts; ++si) {
      if (si == 0x1123u || (mode == EndingsMode::Branching && si == 0x8039u)) {
        continue;
      }
      EXT_EQ(std::memcmp(base_sss.data() + boffs[4] + si * 8u,
                         patched.sss_mkf.data() + poffs[4] + si * 8u, 8u),
             0);
    }

    const Inst hook = get_inst(0x1123u);
    EXT_EQ(hook.op, 0x0003u);  // Unconditional jump
    EXT_EQ(hook.a, static_cast<std::uint16_t>(base_scripts));

    const Inst aunt = get_inst(0x8039u);
    if (mode == EndingsMode::Branching) {
      EXT_EQ(aunt.op, 0x0003u);  // Jump to Saint Aunt hint block
      EXT_TRUE(aunt.a >= base_scripts && aunt.a < total_scripts);
      // Verify Saint Aunt block preserves 0x003D(0x52), 0x29A4, 0x29A5 and returns to 0x803C.
      const Inst a0 = get_inst(aunt.a + 0u);
      const Inst a1 = get_inst(aunt.a + 1u);
      const Inst a2 = get_inst(aunt.a + 2u);
      EXT_EQ(a0.op, 0x003Du);
      EXT_EQ(a0.a, 0x0052u);
      EXT_EQ(a1.op, 0xFFFFu);
      EXT_EQ(a1.a, 0x29A4u);
      EXT_EQ(a2.op, 0xFFFFu);
      EXT_EQ(a2.a, 0x29A5u);
      bool returned_to_803c = false;
      for (std::uint32_t k = aunt.a; k < total_scripts; ++k) {
        const Inst ki = get_inst(k);
        if (ki.op == 0x0003u && ki.a == 0x803Cu) {
          EXT_EQ(get_inst(k - 1u).op, 0x0005u);  // ClearDialog before return
          returned_to_803c = true;
          break;
        }
      }
      EXT_TRUE(returned_to_803c);
    } else {
      EXT_EQ(aunt.op, 0x003Du);  // Untouched outside branching
      EXT_EQ(aunt.a, 0x0052u);
    }

    // Verify all newly emitted instructions stay in bounds and track key semantics.
    std::vector<std::uint32_t> battle_addrs;
    std::vector<std::uint16_t> scene_changes;
    std::unordered_set<std::uint16_t> equip_calls;
    std::unordered_set<std::uint16_t> pearl_inv_checks;
    std::unordered_set<std::uint16_t> pearl_eq_checks;
    std::uint16_t tier_anu_target = 0u;
    std::uint16_t tier_pearls_target = 0u;
    int recovery_triads = 0;
    int fade_out_music_count = 0;
    int gallery_jumps = 0;
    int credits_jumps = 0;
    int backward_menu_loops = 0;

    for (std::uint32_t si = base_scripts; si < total_scripts; ++si) {
      const Inst ins = get_inst(si);
      if (ins.op == 0xFFFFu) {
        EXT_TRUE(ins.a < total_msgs);
      } else if (ins.op == 0x0003u || ins.op == 0x000Au) {
        EXT_TRUE(ins.a < total_scripts);
        if (ins.op == 0x0003u && ins.a == 0x1137u) {
          ++gallery_jumps;
        }
        if (ins.op == 0x0003u && ins.a == 0x1144u) {
          EXT_EQ(get_inst(si - 1u).op, 0x008Bu);  // SetPalette(5) before credits
          EXT_EQ(get_inst(si - 1u).a, 5u);
          ++credits_jumps;
        }
        if (ins.op == 0x0003u && ins.a >= base_scripts && ins.a < si) {
          // Distinguish retry menu loops from boss rematch jumps.
          if (get_inst(ins.a).op == 0x003Bu) {
            ++backward_menu_loops;
          }
        }
      } else if (ins.op == 0x0004u) {
        EXT_TRUE(ins.a < total_scripts);
        if (ins.b == 2u) {
          equip_calls.insert(ins.a);
        }
      } else if (ins.op == 0x0058u) {
        EXT_TRUE(ins.c < total_scripts);
        if (ins.a == 0x0098u && ins.b == 36u) {
          tier_pearls_target = ins.c;
        } else if (ins.b == 1u) {
          // Verify paired 0x0058 -> 0x0003(ok) -> 0x0086(equipped) sequence.
          pearl_inv_checks.insert(ins.a);
          const Inst next_jmp = get_inst(si + 1u);
          EXT_EQ(next_jmp.op, 0x0003u);
          const Inst eq_chk = get_inst(ins.c);
          EXT_EQ(eq_chk.op, 0x0086u);
          EXT_EQ(eq_chk.a, ins.a);
          EXT_EQ(next_jmp.a, static_cast<std::uint16_t>(ins.c + 1u));
        }
      } else if (ins.op == 0x0086u) {
        EXT_TRUE(ins.c < total_scripts);
        pearl_eq_checks.insert(ins.a);
        if (tier_anu_target == 0u) {
          tier_anu_target = ins.c;
        } else {
          EXT_EQ(ins.c, tier_anu_target);
        }
      } else if (ins.op == 0x0007u) {
        EXT_EQ(ins.a, 0x013Bu);  // Water Beast Team 315
        EXT_TRUE(ins.b >= base_scripts && ins.b < total_scripts);
        battle_addrs.push_back(si);
      } else if (ins.op == 0x006Du && ins.b != 0u) {
        EXT_TRUE(ins.b < total_scripts);
      } else if (ins.op == 0x0059u) {
        scene_changes.push_back(ins.a);
      } else if (ins.op == 0x0077u && ins.a == 1u) {
        ++fade_out_music_count;
      } else if (ins.op == 0x0022u && ins.a == 1u && ins.b == 10u &&
                 si + 2u < total_scripts) {
        const Inst cure = get_inst(si + 1u);
        const Inst heal = get_inst(si + 2u);
        EXT_EQ(cure.op, 0x002Cu);
        EXT_EQ(cure.a, 1u);
        EXT_EQ(cure.b, 3u);
        EXT_EQ(heal.op, 0x001Du);
        EXT_EQ(heal.a, 1u);
        EXT_EQ(heal.b, 9999u);
        EXT_EQ(heal.c, 9999u);
        ++recovery_triads;
      }
    }

    // Verify every Phase-2 battle has SetBattleMusic(0x0012), FadeOutMusic on
    // victory, and a defeat-rematch loop with revive+cure+heal and 0x1124 fallback.
    const std::size_t expected_routes = (mode == EndingsMode::Branching) ? 4u : 1u;
    EXT_EQ(battle_addrs.size(), expected_routes);
    EXT_EQ(recovery_triads, static_cast<int>(expected_routes * 2u));
    EXT_EQ(fade_out_music_count, static_cast<int>(expected_routes));
    for (std::uint32_t bi : battle_addrs) {
      EXT_EQ(get_inst(bi - 2u).op, 0x0045u);  // SetBattleMusic (not PlayMusic)
      EXT_EQ(get_inst(bi - 2u).a, 0x0012u);
      EXT_EQ(get_inst(bi - 1u).op, 0x004Au);  // SetBattleField
      EXT_EQ(get_inst(bi - 1u).a, 0x0037u);
      const Inst win_jmp = get_inst(bi + 1u);
      EXT_EQ(win_jmp.op, 0x0003u);
      EXT_EQ(get_inst(win_jmp.a).op, 0x008Bu);     // SetPalette(0)
      EXT_EQ(get_inst(win_jmp.a + 1u).op, 0x0077u); // FadeOutMusic(1)

      const std::uint16_t defeat_addr = get_inst(bi).b;
      bool saw_fallback_branch = false;
      bool saw_defeat_revive = false;
      bool saw_retry_jump = false;
      for (std::uint32_t k = defeat_addr; k < defeat_addr + 24u && k < total_scripts;
           ++k) {
        const Inst ki = get_inst(k);
        if (ki.op == 0x000Au) {
          // JumpIfNo -> canonical_fallback (ClearDialog; Jump 0x1124)
          EXT_EQ(get_inst(ki.a).op, 0x0005u);
          EXT_EQ(get_inst(ki.a + 1u).op, 0x0003u);
          EXT_EQ(get_inst(ki.a + 1u).a, 0x1124u);
          saw_fallback_branch = true;
        } else if (ki.op == 0x0022u && get_inst(k + 1u).op == 0x002Cu &&
                   get_inst(k + 2u).op == 0x001Du) {
          saw_defeat_revive = true;
        } else if (ki.op == 0x0003u && ki.a == bi - 3u) {
          saw_retry_jump = true;
          break;
        }
      }
      EXT_TRUE(saw_fallback_branch);
      EXT_TRUE(saw_defeat_revive);
      EXT_TRUE(saw_retry_jump);
    }

    // Verify per-route epilogue scenes, Yueru equip calls, and credits/gallery targets.
    const std::array<std::uint16_t, 6> expected_equips = {
        0x97B2u, 0x9814u, 0x97EDu, 0x98B4u, 0x984Au, 0x9866u};
    if (mode == EndingsMode::Golden) {
      EXT_EQ(scene_changes.size(), 2u);
      EXT_EQ(scene_changes[0], 173u);
      EXT_EQ(scene_changes[1], 16u);
      EXT_EQ(gallery_jumps, 1);
      EXT_EQ(credits_jumps, 0);
      for (std::uint16_t eq : expected_equips) {
        EXT_TRUE(equip_calls.contains(eq));
      }
    } else if (mode == EndingsMode::Linger) {
      EXT_EQ(scene_changes.size(), 1u);
      EXT_EQ(scene_changes[0], 16u);
      EXT_EQ(gallery_jumps, 0);
      EXT_EQ(credits_jumps, 1);
      EXT_TRUE(equip_calls.empty());
    } else if (mode == EndingsMode::Yueru) {
      EXT_EQ(scene_changes.size(), 1u);
      EXT_EQ(scene_changes[0], 34u);
      EXT_EQ(gallery_jumps, 1);
      EXT_EQ(credits_jumps, 0);
      for (std::uint16_t eq : expected_equips) {
        EXT_TRUE(equip_calls.contains(eq));
      }
    } else if (mode == EndingsMode::Anu) {
      EXT_EQ(scene_changes.size(), 1u);
      EXT_EQ(scene_changes[0], 204u);
      EXT_EQ(gallery_jumps, 0);
      EXT_EQ(credits_jumps, 1);
      EXT_TRUE(equip_calls.empty());
    } else {
      // Branching: all 6 Spirit Pearls (inv OR equipped), 36 Puppet Worms,
      // Tier 1/2 retry loops, and all 4 routes (5 scene transitions).
      for (std::uint16_t pearl :
           {0x0104u, 0x0107u, 0x0108u, 0x0109u, 0x010Au, 0x010Bu}) {
        EXT_TRUE(pearl_inv_checks.contains(pearl));
        EXT_TRUE(pearl_eq_checks.contains(pearl));
      }
      EXT_TRUE(tier_anu_target >= base_scripts && tier_anu_target < total_scripts);
      EXT_TRUE(tier_pearls_target >= base_scripts &&
               tier_pearls_target < total_scripts);
      EXT_EQ(backward_menu_loops, 2);
      EXT_EQ(scene_changes.size(), 5u);
      EXT_EQ(gallery_jumps, 2);
      EXT_EQ(credits_jumps, 2);
    }
  }

  // Verify odd-length base M.MSG is padded cleanly to even byte alignment.
  {
    const auto [odd_sss, odd_msg] =
        make_synthetic_sss_and_msg(0xA534u, 0x2A00u, /*odd_msg_tail=*/true);
    EXT_EQ((odd_msg.size() & 1u), 1u);
    PatchedEndingsArchives patched;
    std::string err;
    EXT_TRUE(build_endings_archive_overrides(EndingsMode::Golden, odd_sss,
                                             odd_msg, {}, patched, &err));
    EXT_EQ((patched.m_msg.size() & 1u), 0u);
    EXT_EQ(patched.m_msg.back(), 0u);
  }

  // 4. Defensive error handling paths in build_endings_archive_overrides
  {
    PatchedEndingsArchives patched;
    std::string err;
    EXT_TRUE(!build_endings_archive_overrides(EndingsMode::Canonical, base_sss,
                                              base_msg, {}, patched, &err));
    EXT_TRUE(err.find("Canonical") != std::string::npos);
    EXT_TRUE(!build_endings_archive_overrides(EndingsMode::Canonical, base_sss,
                                              base_msg, {}, patched, nullptr));

    // Odd-length WOR16.ASC rejected upfront
    const std::array<std::uint8_t, 1> odd_wor16 = {0xA4u};
    err.clear();
    EXT_TRUE(!build_endings_archive_overrides(EndingsMode::Golden, base_sss,
                                              base_msg, odd_wor16, patched, &err));
    EXT_TRUE(err.find("WOR16.ASC") != std::string::npos);

    // Truncated header
    const std::array<std::uint8_t, 12> tiny{};
    EXT_TRUE(!build_endings_archive_overrides(EndingsMode::Golden, tiny,
                                              base_msg, {}, patched, &err));

    // Bad header offset[0] and bad header offset[5] != file size
    auto bad_hdr0 = base_sss;
    ext_write_le32(bad_hdr0.data(), 20u);
    EXT_TRUE(!build_endings_archive_overrides(EndingsMode::Golden, bad_hdr0,
                                              base_msg, {}, patched, &err));
    auto bad_hdr5 = base_sss;
    bad_hdr5.push_back(0u);
    bad_hdr5.push_back(0u);
    EXT_TRUE(!build_endings_archive_overrides(EndingsMode::Golden, bad_hdr5,
                                              base_msg, {}, patched, &err));

    // Non-monotonic header offsets
    auto non_mono = base_sss;
    ext_write_le32(non_mono.data() + 4u, 60u);
    ext_write_le32(non_mono.data() + 8u, 40u);
    EXT_TRUE(!build_endings_archive_overrides(EndingsMode::Golden, non_mono,
                                              base_msg, {}, patched, &err));

    // Misaligned chunk 3 size and too-small chunk 3 (< 8 bytes)
    const std::uint32_t orig_o3 = ext_read_le32(base_sss.data() + 12u);
    const std::uint32_t orig_o4 = ext_read_le32(base_sss.data() + 16u);
    auto bad_c3 = base_sss;
    ext_write_le32(bad_c3.data() + 16u, orig_o4 - 2u);
    EXT_TRUE(!build_endings_archive_overrides(EndingsMode::Golden, bad_c3,
                                              base_msg, {}, patched, &err));
    auto tiny_c3 = base_sss;
    ext_write_le32(tiny_c3.data() + 16u, orig_o3 + 4u);
    EXT_TRUE(!build_endings_archive_overrides(EndingsMode::Golden, tiny_c3,
                                              base_msg, {}, patched, &err));

    // Too-small chunk 4 and misaligned chunk 4 (% 8 != 0)
    const auto [small_sss, small_msg] = make_synthetic_sss_and_msg(16u, 0x2A00u);
    EXT_TRUE(!build_endings_archive_overrides(EndingsMode::Golden, small_sss,
                                              small_msg, {}, patched, &err));
    auto unaligned_c4 = base_sss;
    unaligned_c4.resize(base_sss.size() + 4u, 0u);
    ext_write_le32(unaligned_c4.data() + 20u,
                   static_cast<std::uint32_t>(unaligned_c4.size()));
    EXT_TRUE(!build_endings_archive_overrides(EndingsMode::Golden, unaligned_c4,
                                              base_msg, {}, patched, &err));

    // Non-monotonic chunk 3 msg_offsets
    auto bad_moff = base_sss;
    ext_write_le32(bad_moff.data() + orig_o3 + 4u, 100u);
    ext_write_le32(bad_moff.data() + orig_o3 + 8u, 50u);
    EXT_TRUE(!build_endings_archive_overrides(EndingsMode::Golden, bad_moff,
                                              base_msg, {}, patched, &err));

    // M.MSG shorter than offset sentinel
    std::vector<std::uint8_t> short_msg(4u, 0u);
    EXT_TRUE(!build_endings_archive_overrides(EndingsMode::Golden, base_sss,
                                              short_msg, {}, patched, &err));

    // Chunk 3 message table too small to contain Saint Aunt anchor (<= 0x29A5 + 1)
    const auto [short_m_sss, short_m_msg] =
        make_synthetic_sss_and_msg(0xA534u, 0x100u);
    err.clear();
    EXT_TRUE(!build_endings_archive_overrides(EndingsMode::Golden, short_m_sss,
                                              short_m_msg, {}, patched, &err));
    EXT_TRUE(err.find("message table") != std::string::npos);

    // Exhausted script headroom (>= 0xF000 scripts)
    const auto [huge_sss, huge_msg] =
        make_synthetic_sss_and_msg(0xF000u, 0x2A00u);
    EXT_TRUE(!build_endings_archive_overrides(EndingsMode::Golden, huge_sss,
                                              huge_msg, {}, patched, &err));

    // Message index table limit exceeded (>= 0x7FF0 message offsets)
    const auto [max_m_sss, max_m_msg] =
        make_synthetic_sss_and_msg(0xA534u, 0x7FF0u);
    err.clear();
    EXT_TRUE(!build_endings_archive_overrides(EndingsMode::Golden, max_m_sss,
                                              max_m_msg, {}, patched, &err));
    EXT_TRUE(err.find("message index table limit") != std::string::npos);

    // Mismatched vanilla anchor instructions across every verified anchor slot
    struct AnchorMutation {
      std::uint16_t script_idx;
      std::size_t field_off;  // 0=op, 2=a, 4=b
      std::uint16_t bad_val;
    };
    for (const AnchorMutation& mut : {
             AnchorMutation{0x1123u, 0u, 0x0099u},
             AnchorMutation{0x1124u, 0u, 0x0099u},
             AnchorMutation{0x1137u, 0u, 0x0099u},
             AnchorMutation{0x1137u, 2u, 9u},
             AnchorMutation{0x1144u, 0u, 0x0099u},
             AnchorMutation{0x1144u, 2u, 2u},
             AnchorMutation{0x8039u, 0u, 0x0099u},
             AnchorMutation{0x8039u, 2u, 0x0051u},
             AnchorMutation{0x803Au, 0u, 0x0099u},
             AnchorMutation{0x803Au, 2u, 0x29A0u},
             AnchorMutation{0x803Bu, 0u, 0x0099u},
             AnchorMutation{0x803Bu, 2u, 0x29A0u},
             AnchorMutation{0x803Cu, 0u, 0x0099u},
             AnchorMutation{0x803Cu, 2u, 0x0099u},
             AnchorMutation{0x803Cu, 4u, 35u},
         }) {
      auto bad_anchor = base_sss;
      ext_write_le16(
          bad_anchor.data() + orig_o4 +
              static_cast<std::size_t>(mut.script_idx) * 8u + mut.field_off,
          mut.bad_val);
      EXT_TRUE(!build_endings_archive_overrides(EndingsMode::Golden, bad_anchor,
                                                base_msg, {}, patched, &err));
    }

    // Missing glyph against restricted WOR16.ASC
    const std::array<std::uint8_t, 2> tiny_wor16 = {0xA4u, 0x40u};
    err.clear();
    EXT_TRUE(!build_endings_archive_overrides(EndingsMode::Golden, base_sss,
                                              base_msg, tiny_wor16, patched,
                                              &err));
    EXT_TRUE(err.find("WOR16.ASC") != std::string::npos);
  }

  // 5. VFS read-only overrides, realistic XMS 52/332 KB floors, QuickBASIC AL=02h
  //    in-memory open (zero disk writes), X86Machine boot() lifecycle & CLI checks
  {
    ExtTempDir td("pal_endings_vfs");
    const auto gdir = td.path / "game";
    const auto sdir = td.path / "saves";
    std::filesystem::create_directories(gdir);
    std::filesystem::create_directories(sdir);

    // Realistic-size SSS.MKF (`script_count = 0xA534`, `msg_count = 13260`) so
    // Branching grows both Chunk 3 (> 52 KB) and Chunk 4 (> 332 KB).
    const auto [big_sss, big_msg] =
        make_synthetic_sss_and_msg(0xA534u, 13260u);

    CaseInsensitiveVfs vfs(gdir, sdir);
    std::string err;
    EXT_TRUE(install_endings_vfs_overrides(vfs, EndingsMode::Canonical, &err));
    EXT_TRUE(!vfs.resolve_memory_override("SSS.MKF").has_value());
    EXT_TRUE(!install_endings_vfs_overrides(vfs, EndingsMode::Golden, &err));
    EXT_TRUE(err.find("SSS.MKF") != std::string::npos);

    ext_write_bytes(gdir / "SSS.MKF", big_sss);
    EXT_TRUE(!install_endings_vfs_overrides(vfs, EndingsMode::Golden, &err));
    EXT_TRUE(err.find("M.MSG") != std::string::npos);

    ext_write_bytes(gdir / "M.MSG", big_msg);

    // read_base_asset_bytes defensive rejections & save_dir isolation
    {
      std::vector<std::uint8_t> tmp;
      EXT_TRUE(!vfs.read_base_asset_bytes("CON", tmp));
      EXT_TRUE(!vfs.read_base_asset_bytes("", tmp));
      EXT_TRUE(!vfs.read_base_asset_bytes("../SSS.MKF", tmp));
      EXT_TRUE(!vfs.read_base_asset_bytes("dir/", tmp));
      EXT_TRUE(!vfs.read_base_asset_bytes("NO_SUCH_FILE.DAT", tmp));
      // Poison save_dir with a corrupted SSS.MKF; read_base_asset_bytes must bypass it.
      ext_write_bytes(sdir / "SSS.MKF", {0xDEu, 0xADu, 0xBEu, 0xEFu});
      EXT_TRUE(vfs.read_base_asset_bytes("SSS.MKF", tmp));
      EXT_EQ(tmp.size(), big_sss.size());
      std::filesystem::remove(sdir / "SSS.MKF");
    }

    // Odd-length or missing-glyph WOR16.ASC on disk propagates failure cleanly.
    ext_write_bytes(gdir / "WOR16.ASC", {0xA4u});
    err.clear();
    EXT_TRUE(!install_endings_vfs_overrides(vfs, EndingsMode::Branching, &err));
    EXT_TRUE(err.find("WOR16.ASC") != std::string::npos);
    ext_write_bytes(gdir / "WOR16.ASC", {0xA4u, 0x40u});
    err.clear();
    EXT_TRUE(!install_endings_vfs_overrides(vfs, EndingsMode::Branching, &err));
    EXT_TRUE(err.find("WOR16.ASC") != std::string::npos);
    ext_write_bytes(gdir / "WOR16.ASC", populated_wor16);

    // Targeted XMS override management: pre-register unrelated 78 -> 80 KB floor
    // and verify Branching installs 52 -> >52 KB & 332 -> >332 KB while keeping
    // 78 -> 80 KB intact, and Canonical clears only 52 & 332 while keeping 78 -> 80.
    {
      X86Machine xm_floor;
      auto* e = xm_floor.emu();
      auto& xms = xm_floor.xms();
      xms.set_emb_min_kb_override(78u, 80u);

      EXT_TRUE(install_endings_vfs_overrides(vfs, EndingsMode::Branching, &err,
                                             &xms));
      const auto ov1 = vfs.resolve_memory_override("SSS.MKF");
      const auto msg1 = vfs.resolve_memory_override("M.MSG");
      EXT_TRUE(ov1.has_value() && ov1->size() > big_sss.size());
      EXT_TRUE(msg1.has_value() && msg1->size() > big_msg.size());
      EXT_TRUE(vfs.is_read_only_memory_override("SSS.MKF"));
      EXT_TRUE(vfs.is_read_only_memory_override("M.MSG"));
      EXT_TRUE(!vfs.is_read_only_memory_override("NUL"));
      EXT_TRUE(!vfs.is_read_only_memory_override("sub/SSS.MKF"));
      EXT_TRUE(!vfs.is_read_only_memory_override("../SSS.MKF"));
      EXT_TRUE(!vfs.is_read_only_memory_override("MISSING.DAT"));
      EXT_TRUE(!vfs.resolve_for_write("SSS.MKF", false).has_value());
      EXT_TRUE(!vfs.resolve_for_write("SSS.MKF", true).has_value());
      const auto matches = vfs.find_matching("SSS.MKF");
      EXT_EQ(matches.size(), 1u);
      EXT_EQ(matches[0].attr, 0x01u);  // Read-only attribute

      auto alloc_kb = [&](std::uint16_t req_kb) -> std::uint32_t {
        e->x86.R_AH = 0x09u;
        e->x86.R_DX = req_kb;
        xms.handle_xms_call(e);
        EXT_EQ(e->x86.R_AX, 1u);
        const std::uint16_t h = e->x86.R_DX;
        const std::uint32_t got_kb =
            static_cast<std::uint32_t>(xms.emb(h).size() / 1024u);
        e->x86.R_AH = 0x0Au;
        e->x86.R_DX = h;
        xms.handle_xms_call(e);
        EXT_EQ(e->x86.R_AX, 1u);
        return got_kb;
      };
      EXT_EQ(alloc_kb(78u), 80u);
      EXT_TRUE(alloc_kb(52u) > 52u);
      EXT_TRUE(alloc_kb(332u) > 332u);

      // Repeated install re-reads immutable base file and does not double-patch.
      const std::size_t sz1 = ov1->size();
      EXT_TRUE(install_endings_vfs_overrides(vfs, EndingsMode::Branching, &err,
                                             &xms));
      EXT_EQ(vfs.resolve_memory_override("SSS.MKF")->size(), sz1);
      EXT_EQ(alloc_kb(78u), 80u);

      // Switching to Canonical clears SSS.MKF/M.MSG and 52/332 KB overrides only.
      EXT_TRUE(install_endings_vfs_overrides(vfs, EndingsMode::Canonical, &err,
                                             &xms));
      EXT_TRUE(!vfs.resolve_memory_override("SSS.MKF").has_value());
      EXT_TRUE(!vfs.resolve_memory_override("M.MSG").has_value());
      EXT_EQ(alloc_kb(78u), 80u);
      EXT_EQ(alloc_kb(52u), 52u);
      EXT_EQ(alloc_kb(332u), 332u);
    }

    // Full XmsManager override matrix: 09h, 89h, 0Eh/8Eh, 0Fh/8Fh, 0Bh tail,
    // 0Ah refund, OOM BL=0xA0, clear_emb_min_kb_override, reset() preservation.
    {
      X86Machine xm_xms;
      auto* e = xm_xms.emu();
      auto* ram = xm_xms.guest_ram();
      auto& xms = xm_xms.xms();
      const std::uint32_t total_kb = xms.free_kb();

      xms.set_emb_min_kb_override(0u, 10u);                    // ignored
      xms.set_emb_min_kb_override(332u, 300u);                 // ignored (<)
      xms.set_emb_min_kb_override(332u, 332u);                 // ignored (==)
      xms.set_emb_min_kb_override(332u, XmsManager::kTotalKb + 1u);  // > kTotalKb
      xms.set_emb_min_kb_override(52u, 56u);
      xms.set_emb_min_kb_override(78u, 80u);
      xms.set_emb_min_kb_override(332u, 336u);
      xms.set_emb_min_kb_override(332u, 340u);  // upgrades existing
      xms.set_emb_min_kb_override(332u, 338u);  // non-downgrade

      // Unmatched request stays unmodified while multiple overrides are active.
      e->x86.R_AH = 0x09u;
      e->x86.R_DX = 100u;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 1u);
      const std::uint16_t h_plain = e->x86.R_DX;
      EXT_EQ(xms.emb(h_plain).size(), 100u * 1024u);

      // AH=09h (16-bit) upgrades 332 -> 340; AH=0Eh reports 340; free_kb tracks 340.
      e->x86.R_AH = 0x09u;
      e->x86.R_DX = 332u;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 1u);
      const std::uint16_t h332 = e->x86.R_DX;
      EXT_EQ(xms.emb(h332).size(), 340u * 1024u);
      e->x86.R_AH = 0x0Eu;
      e->x86.R_DX = h332;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 1u);
      EXT_EQ(e->x86.R_DX, 340u);
      EXT_EQ(xms.free_kb(), total_kb - 100u - 340u);

      // AH=89h (32-bit EDX) upgrades 52 -> 56; AH=8Eh reports 56.
      e->x86.R_AH = 0x89u;
      e->x86.R_EDX = 52u;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 1u);
      const std::uint16_t h52 = e->x86.R_DX;
      EXT_EQ(xms.emb(h52).size(), 56u * 1024u);
      e->x86.R_AH = 0x8Eu;
      e->x86.R_DX = h52;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 1u);
      EXT_EQ(e->x86.R_EDX, 56u);

      // AH=0Bh copy into expanded WOR16.FON tail [79872, 80640) of 78 -> 80 KB EMB.
      e->x86.R_AH = 0x09u;
      e->x86.R_DX = 78u;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 1u);
      const std::uint16_t h78 = e->x86.R_DX;
      EXT_EQ(xms.emb(h78).size(), 80u * 1024u);
      const std::uint16_t xfer_seg = 0x2000u;
      const std::uint32_t xfer_lin = static_cast<std::uint32_t>(xfer_seg) << 4;
      for (std::uint32_t i = 0u; i < 768u; ++i) {
        ram[xfer_lin + 0x0100u + i] = static_cast<std::uint8_t>((i * 7u + 5u) & 0xFFu);
      }
      // XMS Move descriptor at 2000:0000: len=768, src=conv 2000:0100, dst=h78+79872
      ext_write_le32(ram + xfer_lin + 0x00u, 768u);
      ext_write_le16(ram + xfer_lin + 0x04u, 0u);
      ext_write_le32(ram + xfer_lin + 0x06u,
                     (static_cast<std::uint32_t>(xfer_seg) << 16) | 0x0100u);
      ext_write_le16(ram + xfer_lin + 0x0Au, h78);
      ext_write_le32(ram + xfer_lin + 0x0Cu, 79872u);
      x86emu_set_seg_register(e, e->x86.R_DS_SEL, xfer_seg);
      e->x86.R_SI = 0x0000u;
      e->x86.R_AH = 0x0Bu;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 1u);
      EXT_EQ(e->x86.R_BL, 0u);
      EXT_EQ(std::memcmp(xms.emb(h78).data() + 79872u,
                         ram + xfer_lin + 0x0100u, 768u),
             0);

      // AH=0Fh / AH=8Fh (Reallocate EMB) also apply resolve_emb_min_kb & track free_kb.
      e->x86.R_AH = 0x0Fu;
      e->x86.R_DX = h_plain;
      e->x86.R_BX = 332u;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 1u);
      EXT_EQ(xms.emb(h_plain).size(), 340u * 1024u);

      e->x86.R_AH = 0x8Fu;
      e->x86.R_DX = h_plain;
      e->x86.R_EBX = 52u;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 1u);
      EXT_EQ(xms.emb(h_plain).size(), 56u * 1024u);

      // AH=0Ah refunds full upgraded sizes.
      for (std::uint16_t h : {h_plain, h332, h52, h78}) {
        e->x86.R_AH = 0x0Au;
        e->x86.R_DX = h;
        xms.handle_xms_call(e);
        EXT_EQ(e->x86.R_AX, 1u);
      }
      EXT_EQ(xms.free_kb(), total_kb);

      // OOM boundary when requested_kb (332) <= free_kb (335) < actual_kb (340).
      e->x86.R_AH = 0x89u;
      e->x86.R_EDX = total_kb - 335u;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 1u);
      EXT_EQ(xms.free_kb(), 335u);
      e->x86.R_AH = 0x09u;
      e->x86.R_DX = 332u;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 0u);
      EXT_EQ(e->x86.R_BL, 0xA0u);
      EXT_EQ(xms.free_kb(), 335u);

      // Targeted clear_emb_min_kb_override removes 332 only; reset() frees handles
      // while preserving remaining 52 -> 56 & 78 -> 80 overrides.
      xms.clear_emb_min_kb_override(332u);
      xms.reset();
      EXT_EQ(xms.free_kb(), total_kb);
      e->x86.R_AH = 0x09u;
      e->x86.R_DX = 332u;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 1u);
      EXT_EQ(xms.emb(e->x86.R_DX).size(), 332u * 1024u);
      e->x86.R_AH = 0x09u;
      e->x86.R_DX = 78u;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 1u);
      EXT_EQ(xms.emb(e->x86.R_DX).size(), 80u * 1024u);
      e->x86.R_AH = 0x89u;
      e->x86.R_EDX = 52u;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 1u);
      EXT_EQ(xms.emb(e->x86.R_DX).size(), 56u * 1024u);

      xms.clear_emb_min_kb_overrides();
      xms.reset();
      e->x86.R_AH = 0x09u;
      e->x86.R_DX = 78u;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 1u);
      EXT_EQ(xms.emb(e->x86.R_DX).size(), 78u * 1024u);
    }

    // Minimal DOS executables for boot() & INT 21h integration tests
    const std::vector<std::uint8_t> stub_exe =
        build_synthetic_mz_exe({0xB8u, 0x00u, 0x4Cu, 0xCDu, 0x21u}, false);
    ext_write_bytes(gdir / "PAL!.EXE", stub_exe);
    ext_write_bytes(gdir / "PALS!.EXE", stub_exe);
    ext_write_bytes(gdir / "PALS.EXE", stub_exe);
    ext_write_bytes(gdir / "INSTALL.EXE", stub_exe);
    ext_write_bytes(gdir / "ROOT.COM", {0x90u, 0xEBu, 0xFEu});

    // [P0] QuickBASIC INT 21h AH=3Dh AL=02h R/W open on read-only virtual
    // SSS.MKF/M.MSG serves patched MemoryFile, blocks create/delete/setattr/write
    // with DOS error 5, writes ZERO bytes to save_dir or game_dir, and works
    // cleanly across consecutive sessions sharing the same persistent save_dir
    // (as well as save_dir == game_dir).
    auto run_dos_ro_open_check = [&](const std::filesystem::path& check_sdir) {
      MachineConfig rw_cfg;
      rw_cfg.game_dir = gdir;
      rw_cfg.save_dir = check_sdir;
      rw_cfg.endings_mode = EndingsMode::Branching;
      X86Machine xm_rw(rw_cfg);
      EXT_TRUE(xm_rw.boot("ROOT.COM"));
      const auto sss_ov = xm_rw.vfs().resolve_memory_override("SSS.MKF");
      const auto msg_ov = xm_rw.vfs().resolve_memory_override("M.MSG");
      EXT_TRUE(sss_ov.has_value() && msg_ov.has_value());

      auto* e = xm_rw.emu();
      auto* ram = xm_rw.guest_ram();
      auto& dos = xm_rw.dos();
      const std::uint16_t str_seg = 0x3000u;
      const std::uint32_t str_lin = static_cast<std::uint32_t>(str_seg) << 4;
      x86emu_set_seg_register(e, e->x86.R_DS_SEL, str_seg);

      for (const auto& [dos_name, expected_sz] : {
               std::make_pair(std::string_view("SSS.MKF"), sss_ov->size()),
               std::make_pair(std::string_view("C:\\M.MSG"), msg_ov->size()),
           }) {
        write_guest_str(ram, str_seg, 0x0000u, dos_name);
        // AH=4300h Get File Attributes -> 0x0001 (read-only)
        e->x86.R_AX = 0x4300u;
        e->x86.R_DX = 0x0000u;
        dos.handle_int21(e);
        EXT_EQ(e->x86.R_EFLG & FB_CF, 0u);
        EXT_EQ(e->x86.R_CX, 0x0001u);

        // AH=4301h Set File Attributes -> Access Denied (5)
        e->x86.R_AX = 0x4301u;
        e->x86.R_CX = 0x0020u;
        e->x86.R_DX = 0x0000u;
        dos.handle_int21(e);
        EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);
        EXT_EQ(e->x86.R_AX, 5u);

        // AH=41h Delete File -> Access Denied (5)
        e->x86.R_AH = 0x41u;
        e->x86.R_DX = 0x0000u;
        dos.handle_int21(e);
        EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);
        EXT_EQ(e->x86.R_AX, 5u);

        // AH=3Ch Create/Truncate -> Access Denied (5)
        e->x86.R_AH = 0x3Cu;
        e->x86.R_CX = 0u;
        e->x86.R_DX = 0x0000u;
        dos.handle_int21(e);
        EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);
        EXT_EQ(e->x86.R_AX, 5u);

        // AH=6Ch Extended Open (replace/truncate existing) -> Access Denied (5)
        e->x86.R_AX = 0x6C00u;
        e->x86.R_BX = 0x0002u;
        e->x86.R_CX = 0u;
        e->x86.R_DX = 0x0002u;  // Replace if exists
        e->x86.R_SI = 0x0000u;
        dos.handle_int21(e);
        EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);
        EXT_EQ(e->x86.R_AX, 5u);

        // AH=3Dh AL=02h (QuickBASIC OPEN FOR BINARY R/W) -> serves MemoryFile!
        e->x86.R_AX = 0x3D02u;
        e->x86.R_DX = 0x0000u;
        dos.handle_int21(e);
        EXT_EQ(e->x86.R_EFLG & FB_CF, 0u);
        const std::uint16_t fh = e->x86.R_AX;
        EXT_TRUE(fh >= 5u);

        // Seek to EOF (AH=4202h) to confirm patched in-memory size
        e->x86.R_AX = 0x4202u;
        e->x86.R_BX = fh;
        e->x86.R_CX = 0u;
        e->x86.R_DX = 0u;
        dos.handle_int21(e);
        EXT_EQ(e->x86.R_EFLG & FB_CF, 0u);
        const std::uint32_t fsize =
            (static_cast<std::uint32_t>(e->x86.R_DX) << 16) | e->x86.R_AX;
        EXT_EQ(fsize, static_cast<std::uint32_t>(expected_sz));

        // Seek to start and read first 4 bytes
        e->x86.R_AX = 0x4200u;
        e->x86.R_BX = fh;
        e->x86.R_CX = 0u;
        e->x86.R_DX = 0u;
        dos.handle_int21(e);
        e->x86.R_AH = 0x3Fu;
        e->x86.R_BX = fh;
        e->x86.R_CX = 4u;
        e->x86.R_DX = 0x0100u;
        dos.handle_int21(e);
        EXT_EQ(e->x86.R_EFLG & FB_CF, 0u);
        EXT_EQ(e->x86.R_AX, 4u);
        if (dos_name == "SSS.MKF") {
          EXT_EQ(ext_read_le32(ram + str_lin + 0x0100u), 24u);
        }

        // Write attempt to read-only MemoryFile fails with Access Denied (5)
        e->x86.R_AH = 0x40u;
        e->x86.R_BX = fh;
        e->x86.R_CX = 4u;
        e->x86.R_DX = 0x0100u;
        dos.handle_int21(e);
        EXT_TRUE((e->x86.R_EFLG & FB_CF) != 0u);
        EXT_EQ(e->x86.R_AX, 5u);

        // Close handle
        e->x86.R_AH = 0x3Eu;
        e->x86.R_BX = fh;
        dos.handle_int21(e);
        EXT_EQ(e->x86.R_EFLG & FB_CF, 0u);
      }

      // Override must STILL exist in memory (never evicted/materialized).
      EXT_TRUE(xm_rw.vfs().is_read_only_memory_override("SSS.MKF"));
      EXT_TRUE(xm_rw.vfs().is_read_only_memory_override("M.MSG"));
    };

    run_dos_ro_open_check(sdir);
    EXT_TRUE(!std::filesystem::exists(sdir / "SSS.MKF"));
    EXT_TRUE(!std::filesystem::exists(sdir / "M.MSG"));
    EXT_EQ(std::filesystem::file_size(gdir / "SSS.MKF"), big_sss.size());
    EXT_EQ(std::filesystem::file_size(gdir / "M.MSG"), big_msg.size());

    // Same check when save_dir == game_dir: original disk files stay 100% untouched.
    run_dos_ro_open_check(gdir);
    EXT_EQ(std::filesystem::file_size(gdir / "SSS.MKF"), big_sss.size());
    EXT_EQ(std::filesystem::file_size(gdir / "M.MSG"), big_msg.size());
    {
      std::vector<std::uint8_t> disk_sss;
      EXT_TRUE(vfs.read_base_asset_bytes("SSS.MKF", disk_sss));
      EXT_TRUE(disk_sss == big_sss);
    }

    // Consecutive X86Machine sessions sharing the same persistent save_dir:
    // Branching -> Golden -> Canonical all succeed with zero warnings.
    for (EndingsMode seq_mode :
         {EndingsMode::Branching, EndingsMode::Golden, EndingsMode::Canonical}) {
      MachineConfig seq_cfg;
      seq_cfg.game_dir = gdir;
      seq_cfg.save_dir = sdir;
      seq_cfg.endings_mode = seq_mode;
      std::ostringstream warn_buf;
      auto* old_cerr = std::cerr.rdbuf(warn_buf.rdbuf());
      X86Machine xm_seq(seq_cfg);
      std::cerr.rdbuf(old_cerr);
      EXT_TRUE(warn_buf.str().empty());
      if (seq_mode == EndingsMode::Canonical) {
        EXT_TRUE(!xm_seq.vfs().resolve_memory_override("SSS.MKF").has_value());
        EXT_TRUE(!xm_seq.vfs().resolve_memory_override("M.MSG").has_value());
        std::vector<std::uint8_t> cur_sss, cur_msg;
        EXT_TRUE(xm_seq.vfs().read_all_bytes("SSS.MKF", cur_sss));
        EXT_TRUE(xm_seq.vfs().read_all_bytes("M.MSG", cur_msg));
        EXT_TRUE(cur_sss == big_sss);
        EXT_TRUE(cur_msg == big_msg);
        auto* e = xm_seq.emu();
        e->x86.R_AH = 0x09u;
        e->x86.R_DX = 78u;
        xm_seq.xms().handle_xms_call(e);
        EXT_EQ(xm_seq.xms().emb(e->x86.R_DX).size(), 80u * 1024u);
        e->x86.R_AH = 0x09u;
        e->x86.R_DX = 52u;
        xm_seq.xms().handle_xms_call(e);
        EXT_EQ(xm_seq.xms().emb(e->x86.R_DX).size(), 52u * 1024u);
        e->x86.R_AH = 0x09u;
        e->x86.R_DX = 332u;
        xm_seq.xms().handle_xms_call(e);
        EXT_EQ(xm_seq.xms().emb(e->x86.R_DX).size(), 332u * 1024u);
      } else {
        EXT_TRUE(xm_seq.vfs().resolve_memory_override("SSS.MKF").has_value());
        EXT_TRUE(xm_seq.vfs().resolve_memory_override("M.MSG").has_value());
        auto* e = xm_seq.emu();
        e->x86.R_AH = 0x09u;
        e->x86.R_DX = 78u;
        xm_seq.xms().handle_xms_call(e);
        EXT_EQ(xm_seq.xms().emb(e->x86.R_DX).size(), 80u * 1024u);
      }
    }

    // X86Machine constructor vs boot() lifecycle: INSTALL.EXE <-> PAL!.EXE /
    // PALS!.EXE / PALS.EXE, lowercase install.exe, and xms_.reset() on reboot.
    {
      MachineConfig inst_cfg;
      inst_cfg.game_dir = gdir;
      inst_cfg.save_dir = sdir;
      inst_cfg.exe_name = "INSTALL.EXE";
      inst_cfg.endings_mode = EndingsMode::Branching;
      X86Machine xm_life(inst_cfg);
      EXT_TRUE(!xm_life.vfs().resolve_memory_override("SSS.MKF").has_value());
      EXT_TRUE(!xm_life.vfs().resolve_memory_override("M.MSG").has_value());
      auto* e = xm_life.emu();
      auto probe_xms_kb = [&](std::uint16_t req_kb) -> std::uint32_t {
        e->x86.R_AH = 0x09u;
        e->x86.R_DX = req_kb;
        xm_life.xms().handle_xms_call(e);
        EXT_EQ(e->x86.R_AX, 1u);
        return static_cast<std::uint32_t>(xm_life.xms().emb(e->x86.R_DX).size() /
                                          1024u);
      };
      // INSTALL.EXE leaves 78 KB un-overridden and allocates a handle to test reset().
      EXT_EQ(probe_xms_kb(78u), 78u);
      EXT_TRUE(xm_life.xms().free_kb() < XmsManager::kTotalKb);

      // Rebooting into PAL!.EXE resets XMS handles and installs endings + 78/52/332 floors.
      EXT_TRUE(xm_life.boot("PAL!.EXE"));
      EXT_EQ(xm_life.xms().free_kb(), XmsManager::kTotalKb);
      EXT_TRUE(xm_life.vfs().resolve_memory_override("SSS.MKF").has_value());
      EXT_TRUE(xm_life.vfs().resolve_memory_override("M.MSG").has_value());
      EXT_EQ(probe_xms_kb(78u), 80u);
      EXT_TRUE(probe_xms_kb(52u) > 52u);
      EXT_TRUE(probe_xms_kb(332u) > 332u);

      // Rebooting into INSTALL.EXE clears overrides and 52/78/332 XMS floors.
      EXT_TRUE(xm_life.boot("INSTALL.EXE"));
      EXT_EQ(xm_life.xms().free_kb(), XmsManager::kTotalKb);
      EXT_TRUE(!xm_life.vfs().resolve_memory_override("SSS.MKF").has_value());
      EXT_TRUE(!xm_life.vfs().resolve_memory_override("M.MSG").has_value());
      EXT_TRUE(!xm_life.vfs().resolve_memory_override("SETUP.DAT").has_value());
      EXT_EQ(probe_xms_kb(78u), 78u);
      EXT_EQ(probe_xms_kb(52u), 52u);
      EXT_EQ(probe_xms_kb(332u), 332u);

      // Rebooting into PALS!.EXE and PALS.EXE installs overrides cleanly too.
      for (const char* alt_exe : {"PALS!.EXE", "PALS.EXE"}) {
        EXT_TRUE(xm_life.boot(alt_exe));
        EXT_EQ(xm_life.xms().free_kb(), XmsManager::kTotalKb);
        EXT_TRUE(xm_life.vfs().resolve_memory_override("SSS.MKF").has_value());
        EXT_TRUE(xm_life.vfs().resolve_memory_override("M.MSG").has_value());
        EXT_EQ(probe_xms_kb(78u), 80u);
        EXT_TRUE(probe_xms_kb(332u) > 332u);
      }
    }
    {
      // Lowercase install.exe also skips overrides at construction.
      MachineConfig lc_cfg;
      lc_cfg.game_dir = gdir;
      lc_cfg.save_dir = sdir;
      lc_cfg.exe_name = "install.exe";
      lc_cfg.endings_mode = EndingsMode::Golden;
      X86Machine xm_lc(lc_cfg);
      EXT_TRUE(!xm_lc.vfs().resolve_memory_override("SSS.MKF").has_value());
    }
    {
      // EmbeddedGameVfs (empty game_dir, personal --embed-game-dir build) + --endings.
      std::vector<EmbeddedRawFile> emb_files = {
          {"SSS.MKF", big_sss},
          {"M.MSG", big_msg},
          {"WOR16.ASC", populated_wor16},
          {"PAL!.EXE", stub_exe},
      };
      std::string emb_err;
      auto evfs = EmbeddedGameVfs::from_raw_files(emb_files, &emb_err);
      EXT_TRUE(evfs != nullptr);
      MachineConfig emb_cfg;
      emb_cfg.save_dir = sdir;
      emb_cfg.embedded_vfs = evfs;
      emb_cfg.endings_mode = EndingsMode::Yueru;
      X86Machine xm_emb(emb_cfg);
      EXT_TRUE(xm_emb.vfs().resolve_memory_override("SSS.MKF").has_value());
      EXT_TRUE(xm_emb.vfs().resolve_memory_override("M.MSG").has_value());
      EXT_TRUE(xm_emb.vfs().is_read_only_memory_override("SSS.MKF"));
      auto* e = xm_emb.emu();
      e->x86.R_AH = 0x09u;
      e->x86.R_DX = 78u;
      xm_emb.xms().handle_xms_call(e);
      EXT_EQ(xm_emb.xms().emb(e->x86.R_DX).size(), 80u * 1024u);
    }
    {
      // Bare directory lacking SSS.MKF warns gracefully without failing construction.
      const auto bare = td.path / "bare";
      std::filesystem::create_directories(bare);
      MachineConfig bare_cfg;
      bare_cfg.game_dir = bare;
      bare_cfg.save_dir = sdir;
      bare_cfg.endings_mode = EndingsMode::Anu;
      std::ostringstream warn_buf;
      auto* old_cerr = std::cerr.rdbuf(warn_buf.rdbuf());
      X86Machine xm_bare(bare_cfg);
      std::cerr.rdbuf(old_cerr);
      EXT_TRUE(!xm_bare.vfs().resolve_memory_override("SSS.MKF").has_value());
      EXT_TRUE(warn_buf.str().find("branching endings patch skipped") !=
               std::string::npos);
    }

    // CLI parser checks for --endings (default, all modes, aliases, case, errors, --help)
    std::ostringstream cout_s, cerr_s;
    ParsedRuntimeCli parsed;
    EXT_EQ(parse_runtime_cli({"pal-linux"}, "pal-linux", parsed, cout_s, cerr_s),
           0);
    EXT_EQ(parsed.opts.endings_mode, EndingsMode::Canonical);

    struct CliEndingsCase {
      const char* val;
      EndingsMode expected;
    };
    for (const CliEndingsCase& c : {
             CliEndingsCase{"canonical", EndingsMode::Canonical},
             CliEndingsCase{"original", EndingsMode::Canonical},
             CliEndingsCase{"1995", EndingsMode::Canonical},
             CliEndingsCase{"default", EndingsMode::Canonical},
             CliEndingsCase{"branching", EndingsMode::Branching},
             CliEndingsCase{"branch", EndingsMode::Branching},
             CliEndingsCase{"all", EndingsMode::Branching},
             CliEndingsCase{"golden", EndingsMode::Golden},
             CliEndingsCase{"REUNION", EndingsMode::Golden},
             CliEndingsCase{"true", EndingsMode::Golden},
             CliEndingsCase{"linger", EndingsMode::Linger},
             CliEndingsCase{"Ling", EndingsMode::Linger},
             CliEndingsCase{"yueru", EndingsMode::Yueru},
             CliEndingsCase{"ANU", EndingsMode::Anu},
         }) {
      EXT_EQ(parse_runtime_cli({"pal-linux", "--endings", c.val}, "pal-linux",
                               parsed, cout_s, cerr_s),
             0);
      EXT_EQ(parsed.opts.endings_mode, c.expected);
      EXT_EQ(parse_runtime_cli({"pal-linux", std::string("--endings=") + c.val},
                               "pal-linux", parsed, cout_s, cerr_s),
             0);
      EXT_EQ(parsed.opts.endings_mode, c.expected);
    }
    // Last-flag-wins override
    EXT_EQ(parse_runtime_cli(
               {"pal-linux", "--endings", "golden", "--endings=canonical"},
               "pal-linux", parsed, cout_s, cerr_s),
           0);
    EXT_EQ(parsed.opts.endings_mode, EndingsMode::Canonical);

    // Invalid / missing / empty values return exit code 2
    EXT_EQ(parse_runtime_cli({"pal-linux", "--endings"}, "pal-linux", parsed,
                             cout_s, cerr_s),
           2);
    EXT_EQ(parse_runtime_cli({"pal-linux", "--endings="}, "pal-linux", parsed,
                             cout_s, cerr_s),
           2);
    EXT_EQ(parse_runtime_cli({"pal-linux", "--endings", ""}, "pal-linux", parsed,
                             cout_s, cerr_s),
           2);
    EXT_EQ(parse_runtime_cli({"pal-linux", "--endings=invalid"}, "pal-linux",
                             parsed, cout_s, cerr_s),
           2);

    // --help prints --endings and all 6 canonical modes
    cout_s.str("");
    EXT_EQ(parse_runtime_cli({"pal-linux", "--help"}, "pal-linux", parsed,
                             cout_s, cerr_s),
           0);
    EXT_TRUE(parsed.show_help);
    EXT_TRUE(cout_s.str().find("--endings") != std::string::npos);
    EXT_TRUE(cout_s.str().find("canonical (default) | branching | golden | linger | yueru | anu") !=
             std::string::npos);
  }
}

void test_audio_xms_dma_and_timing() {
  using namespace pal;

  // 1. XmsManager contiguous physical address allocator, gap reuse, in-place
  //    growth (`ignore_handle`), shrink-to-0 KB, compaction around locked
  //    barriers, `largest_free_kb()`, and physical byte readback (matching
  //    PAL!.EXE's 16-handle VOC.MKF layout below the 16 MiB ISA DMA ceiling).
  {
    X86Machine xm;
    auto* e = xm.emu();
    auto& xms = xm.xms();

    auto alloc_emb = [&](std::uint32_t kb) -> std::uint16_t {
      e->x86.R_AH = 0x09u;
      e->x86.R_DX = static_cast<std::uint16_t>(kb);
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 1u);
      return e->x86.R_DX;
    };
    auto lock_emb = [&](std::uint16_t h) -> std::uint32_t {
      e->x86.R_AH = 0x0Cu;
      e->x86.R_DX = h;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 1u);
      return (static_cast<std::uint32_t>(e->x86.R_DX) << 16) |
             static_cast<std::uint32_t>(e->x86.R_BX);
    };
    auto unlock_emb = [&](std::uint16_t h) {
      e->x86.R_AH = 0x0Du;
      e->x86.R_DX = h;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 1u);
    };
    auto free_emb = [&](std::uint16_t h) {
      e->x86.R_AH = 0x0Au;
      e->x86.R_DX = h;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 1u);
    };

    // AH=88h reports exact physical pool ceiling (kPhysEnd - 1u) and free KB.
    e->x86.R_AH = 0x88u;
    xms.handle_xms_call(e);
    EXT_EQ(e->x86.R_EAX, XmsManager::kTotalKb);
    EXT_EQ(e->x86.R_EDX, XmsManager::kTotalKb);
    EXT_EQ(e->x86.R_ECX, XmsManager::kPhysEnd - 1u);

    // 15 small handles (~1012 KB) + handle #16 (2048 KB VOC.MKF-sized EMB)
    std::vector<std::uint16_t> handles;
    std::uint32_t expected_phys = XmsManager::kPhysBase;
    for (int i = 0; i < 15; ++i) {
      const std::uint32_t kb = (i == 0) ? 116u : 64u;
      const std::uint16_t h = alloc_emb(kb);
      handles.push_back(h);
      EXT_EQ(xms.emb_phys_base(h), expected_phys);
      expected_phys += kb * 1024u;
    }
    const std::uint16_t h16 = alloc_emb(2048u);
    const std::uint32_t h16_phys = lock_emb(h16);
    EXT_EQ(h16_phys, expected_phys);
    EXT_EQ(h16_phys, 0x0020D000u);
    EXT_TRUE(h16_phys + 2048u * 1024u < 0x01000000u);  // < 16 MiB ISA DMA limit!

    // Physical readback: below kPhysBase, exact EMB edges, fast-path hit,
    // cross-handle switch, out-of-range miss, and invalid handles 0 / 999.
    std::uint8_t byte_out = 0x77u;
    EXT_TRUE(!xms.read_physical_byte(XmsManager::kPhysBase - 1u, byte_out));
    EXT_EQ(byte_out, 0x77u);
    EXT_EQ(xms.emb_phys_base(0u), 0u);
    EXT_EQ(xms.emb_phys_base(999u), 0u);
    xms.mutable_emb(h16)[0u] = 0x11u;
    xms.mutable_emb(h16)[0x1234u] = 0xA5u;
    xms.mutable_emb(h16)[0x1235u] = 0x5Au;
    xms.mutable_emb(h16)[2048u * 1024u - 1u] = 0xEEu;
    xms.mutable_emb(handles[0])[0x0010u] = 0x3Cu;
    EXT_TRUE(xms.read_physical_byte(h16_phys, byte_out));
    EXT_EQ(byte_out, 0x11u);
    EXT_TRUE(xms.read_physical_byte(h16_phys + 0x1234u, byte_out));
    EXT_EQ(byte_out, 0xA5u);
    EXT_TRUE(xms.read_physical_byte(h16_phys + 0x1235u, byte_out));  // cache hit
    EXT_EQ(byte_out, 0x5Au);
    EXT_TRUE(xms.read_physical_byte(h16_phys + 2048u * 1024u - 1u, byte_out));
    EXT_EQ(byte_out, 0xEEu);
    EXT_TRUE(!xms.read_physical_byte(h16_phys + 2048u * 1024u, byte_out));
    EXT_TRUE(xms.read_physical_byte(XmsManager::kPhysBase + 0x0010u, byte_out));
    EXT_EQ(byte_out, 0x3Cu);
    EXT_TRUE(!xms.read_physical_byte(0x00F00000u, byte_out));

    // Freeing cached handle invalidates cache; gap reuse, in-place growth
    // (`ignore_handle`), relocating growth (`last_phys_handle_` invalidation),
    // and shrink-to-0 KB (`phys_base = kPhysBase`).
    free_emb(handles[0]);
    EXT_TRUE(!xms.read_physical_byte(XmsManager::kPhysBase + 0x0010u, byte_out));
    const std::uint16_t h_reuse = alloc_emb(32u);
    EXT_EQ(xms.emb_phys_base(h_reuse), XmsManager::kPhysBase);  // first-fit gap!
    xms.mutable_emb(h_reuse)[0x0020u] = 0x7Au;
    EXT_TRUE(xms.read_physical_byte(XmsManager::kPhysBase + 0x0020u, byte_out));
    EXT_EQ(byte_out, 0x7Au);  // primes last_phys_handle_ == h_reuse
    // Grow in-place within the 116 KB hole (32 -> 100 KB): stays at kPhysBase
    // ONLY when allocate_phys_base() ignores h_reuse itself!
    e->x86.R_AH = 0x0Fu;
    e->x86.R_DX = h_reuse;
    e->x86.R_BX = 100u;
    xms.handle_xms_call(e);
    EXT_EQ(e->x86.R_AX, 1u);
    EXT_EQ(xms.emb_phys_base(h_reuse), XmsManager::kPhysBase);
    EXT_TRUE(xms.read_physical_byte(XmsManager::kPhysBase + 0x0020u, byte_out));
    EXT_EQ(byte_out, 0x7Au);  // re-primes last_phys_handle_ == h_reuse
    // Grow beyond the 116 KB hole (100 -> 256 KB): relocates past h16 and
    // invalidates last_phys_handle_ so old address misses and new address hits!
    e->x86.R_AH = 0x0Fu;
    e->x86.R_DX = h_reuse;
    e->x86.R_BX = 256u;
    xms.handle_xms_call(e);
    EXT_EQ(e->x86.R_AX, 1u);
    const std::uint32_t h_reuse_reloc = xms.emb_phys_base(h_reuse);
    EXT_EQ(h_reuse_reloc, h16_phys + 2048u * 1024u);
    EXT_TRUE(!xms.read_physical_byte(XmsManager::kPhysBase + 0x0020u, byte_out));
    EXT_TRUE(xms.read_physical_byte(h_reuse_reloc + 0x0020u, byte_out));
    EXT_EQ(byte_out, 0x7Au);
    // Shrink to 0 KB via AH=8Fh resets phys_base to kPhysBase and invalidates cache.
    e->x86.R_AH = 0x8Fu;
    e->x86.R_DX = h_reuse;
    e->x86.R_EBX = 0u;
    xms.handle_xms_call(e);
    EXT_EQ(e->x86.R_AX, 1u);
    EXT_EQ(xms.emb_phys_base(h_reuse), XmsManager::kPhysBase);
    EXT_TRUE(!xms.read_physical_byte(h_reuse_reloc + 0x0020u, byte_out));
    EXT_TRUE(!xms.read_physical_byte(XmsManager::kPhysBase, byte_out));
    // Reallocating a locked handle fails with BL=0xAB and preserves phys_base.
    e->x86.R_AH = 0x0Fu;
    e->x86.R_DX = h16;
    e->x86.R_BX = 64u;
    xms.handle_xms_call(e);
    EXT_EQ(e->x86.R_AX, 0u);
    EXT_EQ(e->x86.R_BL, 0xABu);
    EXT_EQ(xms.emb_phys_base(h16), h16_phys);
    // 0 KB EMB allocation returns kPhysBase cleanly and does not shadow reads.
    const std::uint16_t h_zero = alloc_emb(0u);
    EXT_EQ(xms.emb_phys_base(h_zero), XmsManager::kPhysBase);
    EXT_TRUE(!xms.read_physical_byte(XmsManager::kPhysBase, byte_out));
    // Prime last_phys_handle_ on h16, then verify reset() invalidates cache.
    EXT_TRUE(xms.read_physical_byte(h16_phys + 0x1234u, byte_out));
    EXT_EQ(byte_out, 0xA5u);
    unlock_emb(h16);
    xms.reset();
    EXT_TRUE(!xms.read_physical_byte(h16_phys + 0x1234u, byte_out));
    EXT_EQ(xms.free_kb(), XmsManager::kTotalKb);

    // 1b. Unlocked compaction under fragmentation keeps all EMBs < kPhysEnd
    //     (both AH=09h/89h allocation and AH=0Fh realloc growth).
    {
      const std::uint16_t h_a = alloc_emb(10000u);
      const std::uint16_t h_b = alloc_emb(1000u);
      xms.mutable_emb(h_b)[0u] = 0xBEu;
      const std::uint32_t old_b_phys = xms.emb_phys_base(h_b);
      EXT_TRUE(xms.read_physical_byte(old_b_phys, byte_out));
      EXT_EQ(byte_out, 0xBEu);  // prime last_phys_handle_ on h_b
      free_emb(h_a);
      EXT_EQ(xms.free_kb(), 15384u);
      EXT_EQ(xms.largest_free_kb(), 15384u);
      // 12000 KB misses both [0,10000) and [11000,16384) -> compacts h_b down!
      e->x86.R_AH = 0x89u;
      e->x86.R_EDX = 12000u;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 1u);
      const std::uint16_t h_c = e->x86.R_DX;
      EXT_EQ(xms.emb_phys_base(h_b), XmsManager::kPhysBase);
      EXT_EQ(xms.emb_phys_base(h_c), XmsManager::kPhysBase + 1000u * 1024u);
      EXT_TRUE(xms.emb_phys_base(h_c) + 12000u * 1024u <= XmsManager::kPhysEnd);
      EXT_TRUE(xms.read_physical_byte(XmsManager::kPhysBase, byte_out));
      EXT_EQ(byte_out, 0xBEu);
      // Old h_b physical address now belongs to zero-filled h_c (cache cleared!).
      EXT_TRUE(xms.read_physical_byte(old_b_phys, byte_out));
      EXT_EQ(byte_out, 0x00u);

      // Realloc growth triggering unlocked compaction to fill exact 16384 KB pool.
      free_emb(h_b);
      const std::uint16_t h_d = alloc_emb(500u);
      const std::uint16_t h_e = alloc_emb(500u);
      free_emb(h_d);
      e->x86.R_AH = 0x0Fu;
      e->x86.R_DX = h_c;
      e->x86.R_BX = 15884u;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 1u);
      EXT_EQ(xms.emb_phys_base(h_e), XmsManager::kPhysBase);
      EXT_EQ(xms.emb_phys_base(h_c), XmsManager::kPhysBase + 500u * 1024u);
      EXT_EQ(xms.free_kb(), 0u);
      EXT_EQ(xms.largest_free_kb(), 0u);
      e->x86.R_AH = 0x08u;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 0u);
      EXT_EQ(e->x86.R_DX, 0u);
      EXT_EQ(e->x86.R_BL, 0xA0u);
    }

    // 1c. Locked barriers: largest_free_kb() differs from free_kb() in AH=08h/88h,
    //     unplaceable alloc/realloc fails atomically with BL=0xA0, and unlocked
    //     handles still compact around locked barriers (including reserve-then-pack
    //     and binary-search largest_free_kb()).
    {
      xms.reset();
      const std::uint16_t h_a = alloc_emb(6000u);
      const std::uint16_t h_l = alloc_emb(1000u);
      const std::uint16_t h_b = alloc_emb(2000u);
      const std::uint32_t l_phys = lock_emb(h_l);
      EXT_EQ(l_phys, XmsManager::kPhysBase + 6000u * 1024u);
      const std::uint32_t b_phys_before = xms.emb_phys_base(h_b);
      free_emb(h_a);

      // Total free = 13384 KB, but locked h_l splits pool into 6000 KB and 9384 KB.
      e->x86.R_AH = 0x08u;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 9384u);
      EXT_EQ(e->x86.R_DX, 13384u);
      EXT_EQ(e->x86.R_BL, 0x00u);
      e->x86.R_AH = 0x88u;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_EAX, 9384u);
      EXT_EQ(e->x86.R_EDX, 13384u);
      EXT_EQ(e->x86.R_ECX, XmsManager::kPhysEnd - 1u);

      // 10000 KB <= free_kb (13384), but > max gap (9384) -> BL=0xA0, no mutation.
      e->x86.R_AH = 0x09u;
      e->x86.R_DX = 10000u;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 0u);
      EXT_EQ(e->x86.R_BL, 0xA0u);
      EXT_EQ(xms.emb_phys_base(h_l), l_phys);
      EXT_EQ(xms.emb_phys_base(h_b), b_phys_before);
      EXT_EQ(xms.free_kb(), 13384u);

      // Growing h_b to 10000 KB also fails atomically with BL=0xA0.
      e->x86.R_AH = 0x0Fu;
      e->x86.R_DX = h_b;
      e->x86.R_BX = 10000u;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 0u);
      EXT_EQ(e->x86.R_BL, 0xA0u);
      EXT_EQ(xms.emb_phys_base(h_b), b_phys_before);

      // 9000 KB fits once unlocked h_b compacts into left gap [0, 2000).
      const std::uint16_t h_big = alloc_emb(9000u);
      EXT_EQ(xms.emb_phys_base(h_l), l_phys);  // locked barrier immovable
      EXT_EQ(xms.emb_phys_base(h_b), XmsManager::kPhysBase);
      EXT_EQ(xms.emb_phys_base(h_big), XmsManager::kPhysBase + 7000u * 1024u);
      unlock_emb(h_l);
    }
    {
      // Multi-barrier packing: exercises FFD/BFD + reserve-then-pack + binary
      // search in largest_free_kb() when unlocked blocks cannot all vacate hi.
      xms.reset();
      const std::uint16_t u1 = alloc_emb(3500u);   // [0, 3500)
      const std::uint16_t pad1 = alloc_emb(500u);  // [3500, 4000)
      const std::uint16_t l1 = alloc_emb(500u);    // [4000, 4500) locked
      const std::uint16_t u2 = alloc_emb(3500u);   // [4500, 8000)
      const std::uint16_t pad2 = alloc_emb(1500u); // [8000, 9500)
      const std::uint16_t l2 = alloc_emb(500u);    // [9500, 10000) locked
      const std::uint16_t pad3 = alloc_emb(2000u); // [10000, 12000)
      const std::uint16_t u3 = alloc_emb(3500u);   // [12000, 15500)
      const std::uint32_t l1_phys = lock_emb(l1);
      const std::uint32_t l2_phys = lock_emb(l2);
      free_emb(pad1);
      free_emb(pad2);
      free_emb(pad3);
      (void)u1;
      (void)u2;
      (void)u3;
      // Gaps around locked barriers are 4000, 5000, 6384 KB; each holds at
      // most one 3500 KB unlocked block -> max contiguous alloc = 6384 - 3500 = 2884.
      EXT_EQ(xms.free_kb(), 4884u);
      EXT_EQ(xms.largest_free_kb(), 2884u);
      e->x86.R_AH = 0x09u;
      e->x86.R_DX = 2885u;
      xms.handle_xms_call(e);
      EXT_EQ(e->x86.R_AX, 0u);
      EXT_EQ(e->x86.R_BL, 0xA0u);
      const std::uint16_t h_exact = alloc_emb(2884u);
      EXT_TRUE(xms.emb_phys_base(h_exact) + 2884u * 1024u <= XmsManager::kPhysEnd);
      EXT_EQ(xms.emb_phys_base(l1), l1_phys);
      EXT_EQ(xms.emb_phys_base(l2), l2_phys);
      unlock_emb(l1);
      unlock_emb(l2);
    }
    {
      // Reserve-then-pack success path: Gap0=[0,6000), L1=[6000,6500),
      // Gap1=[6500,13500) (7000 KB), L2=[13500,16384). With U1=3500 & U2=3500,
      // requesting 6000 KB fails naive compaction (splits U1/U2 across Gap0/Gap1)
      // and succeeds by reserving Gap0 and packing U1+U2 into Gap1.
      xms.reset();
      const std::uint16_t g0 = alloc_emb(6000u);
      const std::uint16_t l1 = alloc_emb(500u);
      const std::uint16_t u1 = alloc_emb(3500u);
      const std::uint16_t u2 = alloc_emb(3500u);
      const std::uint16_t l2 = alloc_emb(2884u);
      const std::uint32_t l1_phys = lock_emb(l1);
      const std::uint32_t l2_phys = lock_emb(l2);
      free_emb(g0);
      // Put U1 at Gap0 and U2 in Gap1 so naive address-order/FFD/BFD all keep
      // U1 in Gap0 and fail to open a 6000 KB span.
      const std::uint16_t g0_re = alloc_emb(3500u);
      free_emb(u1);
      (void)g0_re;
      (void)u2;
      EXT_EQ(xms.largest_free_kb(), 6000u);
      const std::uint16_t h_res = alloc_emb(6000u);
      EXT_EQ(xms.emb_phys_base(h_res), XmsManager::kPhysBase);
      EXT_EQ(xms.emb_phys_base(l1), l1_phys);
      EXT_EQ(xms.emb_phys_base(l2), l2_phys);
      unlock_emb(l1);
      unlock_emb(l2);
    }
  }

  // 2. MixedAudio 24-bit ISA DMA playback: locked XMS EMB (page >= 0x20),
  //    64 KB page wrap (0xFFFF -> 0x0000), EMS slots 0..3 + boundary crossing
  //    + unmapped slot, HMA (0x10xxxx), unmapped high phys, and null guest RAM.
  {
    X86Machine xm;
    auto* e = xm.emu();
    auto& xms = xm.xms();
    auto& audio = xm.audio();

    // Allocate 1024 KB dummy block + 256 KB sound block so sound block starts
    // at 0x00210000 (ISA DMA page 0x21 -- bits 4..7 non-zero!).
    e->x86.R_AH = 0x09u;
    e->x86.R_DX = 1024u;
    xms.handle_xms_call(e);
    EXT_EQ(e->x86.R_AX, 1u);
    const std::uint16_t dummy_h = e->x86.R_DX;
    e->x86.R_AH = 0x09u;
    e->x86.R_DX = 256u;
    xms.handle_xms_call(e);
    EXT_EQ(e->x86.R_AX, 1u);
    const std::uint16_t voc_h = e->x86.R_DX;
    e->x86.R_AH = 0x0Cu;
    e->x86.R_DX = voc_h;
    xms.handle_xms_call(e);
    EXT_EQ(e->x86.R_AX, 1u);
    const std::uint32_t voc_phys =
        (static_cast<std::uint32_t>(e->x86.R_DX) << 16) |
        static_cast<std::uint32_t>(e->x86.R_BX);
    EXT_EQ(voc_phys, 0x00210000u);

    // Fill dummy XMS block, unused EMB bytes, and conventional RAM alias
    // (0x010000) with 0x80 silence so zero-byte reads cannot false-pass!
    auto dummy_emb = xms.mutable_emb(dummy_h);
    std::memset(dummy_emb.data(), 0x80, dummy_emb.size());
    auto emb = xms.mutable_emb(voc_h);
    std::memset(emb.data(), 0x80, emb.size());
    std::memset(xm.guest_ram() + 0x010000u, 0x80, 512u);
    for (std::size_t i = 0; i < 256u; ++i) {
      emb[0x0100u + i] = (i & 1u) ? 0xE0u : 0x20u;
    }

    auto play_dma = [&](std::uint32_t phys, std::uint16_t count_minus_1) {
      audio.port_out8(0x022Cu, 0xD1u);  // speaker on
      audio.port_out8(0x000Au, 0x05u);  // mask ch1
      audio.port_out8(0x000Cu, 0x00u);  // clear flip-flop
      audio.port_out8(0x000Bu, 0x49u);  // single read ch1
      audio.port_out8(0x0083u, static_cast<std::uint8_t>((phys >> 16) & 0xFFu));
      audio.port_out8(0x0002u, static_cast<std::uint8_t>(phys & 0xFFu));
      audio.port_out8(0x0002u, static_cast<std::uint8_t>((phys >> 8) & 0xFFu));
      audio.port_out8(0x0003u, static_cast<std::uint8_t>(count_minus_1 & 0xFFu));
      audio.port_out8(0x0003u, static_cast<std::uint8_t>((count_minus_1 >> 8) & 0xFFu));
      audio.port_out8(0x000Au, 0x01u);  // unmask ch1
      audio.port_out8(0x022Cu, 0x40u);
      audio.port_out8(0x022Cu, 0xA6u);  // ~11025 Hz
      audio.port_out8(0x022Cu, 0x14u);
      audio.port_out8(0x022Cu, static_cast<std::uint8_t>(count_minus_1 & 0xFFu));
      audio.port_out8(0x022Cu, static_cast<std::uint8_t>((count_minus_1 >> 8) & 0xFFu));
    };

    auto pull_min_max_pcm = [&](MixedAudio& dev, std::int16_t& min_s,
                                std::int16_t& max_s) {
      min_s = 0;
      max_s = 0;
      const std::uint32_t avail = dev.buffered_frames();
      std::vector<std::int16_t> buf(static_cast<std::size_t>(avail) * 2u, 0);
      if (avail > 0u) {
        EXT_EQ(dev.pull_stereo_s16(buf.data(), avail), avail);
        for (std::uint32_t i = 0u; i < avail; ++i) {
          min_s = std::min(min_s, buf[static_cast<std::size_t>(i) * 2u]);
          max_s = std::max(max_s, buf[static_cast<std::size_t>(i) * 2u]);
        }
      }
    };

    // 2a. XMS locked EMB DMA read (page 0x21): verify both + and - PCM swings
    //     within +/-14400 (0x00 bytes would produce -19200 and no positive swing).
    audio.drain_consumer();
    audio.reset_peak_samples();
    const std::uint64_t irq_before_2a = audio.sb_irq_count();
    play_dma(voc_phys + 0x0100u, 255u);
    audio.advance_seconds(0.030);
    EXT_EQ(audio.sb_irq_count(), irq_before_2a + 1u);
    EXT_TRUE(audio.peak_sfx_sample() > 10000 && audio.peak_sfx_sample() <= 14400);
    std::int16_t min_s = 0, max_s = 0;
    pull_min_max_pcm(audio, min_s, max_s);
    EXT_TRUE(max_s > 10000 && max_s <= 14400);
    EXT_TRUE(min_s < -10000 && min_s >= -14400);

    // 2b. 8237A 64 KB ISA DMA page wrap (0x21FFF0..0x21FFFF wraps to 0x210000,
    //     staying in page 0x21 rather than spilling into page 0x22 = 0x220000).
    std::memset(emb.data(), 0x80, emb.size());
    std::memset(emb.data() + 0x0000u, 0xE0, 128u);  // page 0x21 offset 0x0000
    // Page 0x22 (emb[0x10000..]) remains 0x80 silence!
    audio.port_out8(0x022Cu, 0xD3u);
    audio.drain_consumer();
    audio.reset_peak_samples();
    const std::uint64_t irq_before_wrap = audio.sb_irq_count();
    play_dma(voc_phys + 0xFFF0u, 127u);  // 16 bytes at 0xFFF0..0xFFFF + 112 at 0x0000..0x006F
    audio.advance_seconds(0.020);
    EXT_EQ(audio.sb_irq_count(), irq_before_wrap + 1u);
    pull_min_max_pcm(audio, min_s, max_s);
    EXT_TRUE(max_s > 10000 && max_s <= 14400);
    EXT_EQ(min_s, 0);

    // 2c. EMS page frame DMA reads across slots 1..3 (0xD4000, 0xD8000, 0xDC000),
    //     slot 0 -> slot 1 boundary crossing (0xD3FF8..0xD4077), and unmapped slot.
    std::memset(xm.guest_ram() + 0xD0000u, 0x80, 0x10000u);
    e->x86.R_AH = 0x43u;
    e->x86.R_BX = 4u;
    xm.ems().handle_int67(e);
    EXT_EQ(e->x86.R_AH, 0x00u);
    const std::uint16_t ems_h = e->x86.R_DX;
    for (std::uint16_t slot = 0u; slot < 4u; ++slot) {
      e->x86.R_AX = static_cast<std::uint16_t>(0x4400u | slot);
      e->x86.R_BX = slot;
      e->x86.R_DX = ems_h;
      xm.ems().handle_int67(e);
      EXT_EQ(e->x86.R_AH, 0x00u);
      // Fill every mapped EMS slot with 0x80 silence first (no 0x00 false passes).
      std::memset(xm.ems().phys_slot_ptr(slot), 0x80, EmsManager::kEmsPageBytes);
    }
    for (const std::uint32_t ems_addr :
         {0x0D4000u, 0x0D8000u + 0x3E00u, 0x0DC000u + 0x3F00u}) {
      for (std::uint32_t i = 0u; i < 256u; ++i) {
        x86emu_write_byte_noperm(e, ems_addr + i, (i & 1u) ? 0xE0u : 0x20u);
      }
      audio.port_out8(0x022Cu, 0xD3u);
      audio.drain_consumer();
      audio.reset_peak_samples();
      const std::uint64_t irq_before = audio.sb_irq_count();
      play_dma(ems_addr, 255u);
      audio.advance_seconds(0.030);
      EXT_EQ(audio.sb_irq_count(), irq_before + 1u);
      pull_min_max_pcm(audio, min_s, max_s);
      EXT_TRUE(max_s > 10000 && max_s <= 14400);
      EXT_TRUE(min_s < -10000 && min_s >= -14400);
    }
    // Slot 0 -> Slot 1 boundary crossing: 8 bytes of 0x80 in slot 0 + 120 bytes
    // of 0xE0 in slot 1 (starting at 0xD4000).
    std::memset(xm.ems().phys_slot_ptr(0u), 0x80, EmsManager::kEmsPageBytes);
    std::memset(xm.ems().phys_slot_ptr(1u), 0x80, EmsManager::kEmsPageBytes);
    for (std::uint32_t i = 0u; i < 120u; ++i) {
      x86emu_write_byte_noperm(e, 0x0D4000u + i, 0xE0u);
    }
    audio.port_out8(0x022Cu, 0xD3u);
    audio.drain_consumer();
    audio.reset_peak_samples();
    const std::uint64_t irq_before_cross = audio.sb_irq_count();
    play_dma(0x0D3FF8u, 127u);
    audio.advance_seconds(0.020);
    EXT_EQ(audio.sb_irq_count(), irq_before_cross + 1u);
    pull_min_max_pcm(audio, min_s, max_s);
    EXT_TRUE(max_s > 10000 && max_s <= 14400);
    EXT_EQ(min_s, 0);

    // Unmapped EMS slot 1 reads unmapped_frame_ (filled with 0x80) instead of
    // stale logical page 1 (which still holds 0xE0).
    e->x86.R_AX = 0x4401u;
    e->x86.R_BX = 0xFFFFu;
    e->x86.R_DX = ems_h;
    xm.ems().handle_int67(e);
    EXT_EQ(e->x86.R_AH, 0x00u);
    std::memset(xm.ems().phys_slot_ptr(1u), 0x80, EmsManager::kEmsPageBytes);
    audio.port_out8(0x022Cu, 0xD3u);
    audio.reset_peak_samples();
    const std::uint64_t irq_before_unmap = audio.sb_irq_count();
    play_dma(0x0D4000u, 127u);
    audio.advance_seconds(0.020);
    EXT_EQ(audio.sb_irq_count(), irq_before_unmap + 1u);
    EXT_EQ(audio.peak_sfx_sample(), 0);

    // 2d. HMA (0x101000, dma_page_ = 0x10) falls through EMS/XMS into guest_ram_.
    std::memset(xm.guest_ram() + 0x001000u, 0x80, 256u);  // low-RAM alias silent
    for (std::size_t i = 0; i < 256u; ++i) {
      xm.guest_ram()[0x101000u + i] = (i & 1u) ? 0xE0u : 0x20u;
    }
    audio.port_out8(0x022Cu, 0xD3u);
    audio.drain_consumer();
    audio.reset_peak_samples();
    const std::uint64_t irq_before_hma = audio.sb_irq_count();
    play_dma(0x101000u, 255u);
    audio.advance_seconds(0.030);
    EXT_EQ(audio.sb_irq_count(), irq_before_hma + 1u);
    pull_min_max_pcm(audio, min_s, max_s);
    EXT_TRUE(max_s > 10000 && max_s <= 14400);
    EXT_TRUE(min_s < -10000 && min_s >= -14400);

    // 2e. Unmapped high physical address (0xF00000) reads 0x80 silence & fires IRQ.
    audio.port_out8(0x022Cu, 0xD3u);
    audio.reset_peak_samples();
    const std::uint64_t irq_before_2e = audio.sb_irq_count();
    play_dma(0x00F00000u, 127u);
    audio.advance_seconds(0.020);
    EXT_EQ(audio.sb_irq_count(), irq_before_2e + 1u);
    EXT_EQ(audio.peak_sfx_sample(), 0);

    // 2f. guest_ram_ == nullptr with XMS attached still plays XMS DMA cleanly
    //     and returns 0x80 silence for conventional RAM addresses.
    {
      for (std::size_t i = 0; i < 256u; ++i) {
        emb[0x0100u + i] = (i & 1u) ? 0xE0u : 0x20u;
      }
      MixedAudio no_ram_audio;
      no_ram_audio.attach_memory_managers(nullptr, &xms);
      auto play_on = [&](std::uint32_t phys, std::uint16_t cnt) {
        no_ram_audio.port_out8(0x022Cu, 0xD1u);
        no_ram_audio.port_out8(0x000Au, 0x05u);
        no_ram_audio.port_out8(0x000Cu, 0x00u);
        no_ram_audio.port_out8(0x000Bu, 0x49u);
        no_ram_audio.port_out8(0x0083u, static_cast<std::uint8_t>((phys >> 16) & 0xFFu));
        no_ram_audio.port_out8(0x0002u, static_cast<std::uint8_t>(phys & 0xFFu));
        no_ram_audio.port_out8(0x0002u, static_cast<std::uint8_t>((phys >> 8) & 0xFFu));
        no_ram_audio.port_out8(0x0003u, static_cast<std::uint8_t>(cnt & 0xFFu));
        no_ram_audio.port_out8(0x0003u, static_cast<std::uint8_t>((cnt >> 8) & 0xFFu));
        no_ram_audio.port_out8(0x000Au, 0x01u);
        no_ram_audio.port_out8(0x022Cu, 0x40u);
        no_ram_audio.port_out8(0x022Cu, 0xA6u);
        no_ram_audio.port_out8(0x022Cu, 0x14u);
        no_ram_audio.port_out8(0x022Cu, static_cast<std::uint8_t>(cnt & 0xFFu));
        no_ram_audio.port_out8(0x022Cu, static_cast<std::uint8_t>((cnt >> 8) & 0xFFu));
      };
      play_on(voc_phys + 0x0100u, 255u);
      no_ram_audio.advance_seconds(0.030);
      EXT_EQ(no_ram_audio.sb_irq_count(), 1u);
      pull_min_max_pcm(no_ram_audio, min_s, max_s);
      EXT_TRUE(max_s > 10000 && max_s <= 14400);
      EXT_TRUE(min_s < -10000 && min_s >= -14400);

      no_ram_audio.port_out8(0x022Cu, 0xD3u);
      no_ram_audio.reset_peak_samples();
      play_on(0x000100u, 63u);
      no_ram_audio.advance_seconds(0.015);
      EXT_EQ(no_ram_audio.sb_irq_count(), 2u);
      EXT_EQ(no_ram_audio.peak_sfx_sample(), 0);
    }
  }

  // 3. DSP commands (0xE2, 0xD1 off->on / paused-DMA / redundant, 0xD3 reset,
  //    0x80 silence completion), prefill_silence() / request_prefill_silence()
  //    across 8192-frame wrap, and exact soft_limit_s16 (general + OPL2 fast path).
  {
    std::vector<std::uint8_t> ram(65536u, 0x00u);  // 0x00 bytes like BDA at boot
    std::memset(ram.data() + 0x2000u, 0x80, 256u);
    MixedAudio a;
    a.attach_guest_ram(ram.data(), ram.size());
    a.port_out8(0x0226u, 1u);
    a.port_out8(0x0226u, 0u);
    EXT_EQ(a.port_in8(0x022Au), 0xAAu);

    // 3a. 0xE2 DMA ID consumes 1 parameter without desyncing subsequent commands.
    a.port_out8(0x022Cu, 0xE2u);
    a.port_out8(0x022Cu, 0xD1u);  // parameter byte, NOT Speaker On!
    a.port_out8(0x022Cu, 0xD8u);
    EXT_EQ(a.port_in8(0x022Au), 0x00u);  // speaker still OFF
    a.port_out8(0x022Cu, 0xE1u);
    EXT_EQ(a.port_in8(0x022Au), 0x02u);
    EXT_EQ(a.port_in8(0x022Au), 0x01u);

    // 3b. 1-byte Auto-IRQ probe reads 0x00 while speaker is OFF; verify IRQ 7
    //     actually fired (latching 0x00), then 0xD1 must NOT emit a -19200 pop!
    a.port_out8(0x000Cu, 0u);
    a.port_out8(0x0083u, 0u);
    a.port_out8(0x0002u, 0x00u);
    a.port_out8(0x0002u, 0x10u);
    a.port_out8(0x0003u, 0x00u);
    a.port_out8(0x0003u, 0x00u);
    a.port_out8(0x000Au, 0x01u);
    a.port_out8(0x022Cu, 0x14u);
    a.port_out8(0x022Cu, 0x00u);
    a.port_out8(0x022Cu, 0x00u);
    a.advance_seconds(0.010);
    EXT_EQ(a.sb_irq_count(), 1u);
    a.port_out8(0x022Cu, 0xD1u);
    a.reset_peak_samples();
    a.advance_seconds(0.015);
    EXT_EQ(a.peak_sfx_sample(), 0);

    // 3c. 0xD1 off->on during paused DMA (0xD0) discards muted 0x00 sample.
    a.port_out8(0x022Cu, 0xD3u);  // speaker off
    a.port_out8(0x000Cu, 0u);
    a.port_out8(0x0083u, 0u);
    a.port_out8(0x0002u, 0x00u);
    a.port_out8(0x0002u, 0x10u);
    a.port_out8(0x0003u, 0x7Fu);  // 128 bytes of 0x00
    a.port_out8(0x0003u, 0x00u);
    a.port_out8(0x000Au, 0x01u);
    a.port_out8(0x022Cu, 0x14u);
    a.port_out8(0x022Cu, 0x7Fu);
    a.port_out8(0x022Cu, 0x00u);
    a.advance_seconds(0.002);     // latches 0x00 while DMA still active
    a.port_out8(0x022Cu, 0xD0u);  // pause DMA
    a.port_out8(0x022Cu, 0xD1u);  // off->on while paused -> clears 0x00
    a.reset_peak_samples();
    a.advance_seconds(0.005);
    EXT_EQ(a.peak_sfx_sample(), 0);
    a.port_out8(0x022Cu, 0xD3u);
    a.port_out8(0x022Cu, 0xD4u);  // resume and drain DMA while muted
    a.advance_seconds(0.020);
    EXT_EQ(a.sb_irq_count(), 2u);

    // 3d. Redundant 0xD1 while speaker already ON must NOT clobber Direct DAC!
    a.port_out8(0x022Cu, 0xD1u);  // off -> on
    a.port_out8(0x022Cu, 0x10u);
    a.port_out8(0x022Cu, 0xE0u);  // Direct DAC = +96 * 150 = +14400
    a.port_out8(0x022Cu, 0xD1u);  // redundant Speaker On
    a.reset_peak_samples();
    a.advance_seconds(0.005);
    EXT_EQ(a.peak_sfx_sample(), 14400);

    // 3e. Standalone 0xD3 resets sb_cur_sample_/sb_prev_sample_ even when
    //     subsequent 0xD1 arrives during active (unpaused) DMA on 0x80 RAM.
    a.port_out8(0x022Cu, 0x10u);
    a.port_out8(0x022Cu, 0xE0u);
    a.port_out8(0x022Cu, 0xD3u);  // clears 0xE0 -> 0x80
    a.port_out8(0x000Cu, 0u);
    a.port_out8(0x0083u, 0u);
    a.port_out8(0x0002u, 0x00u);
    a.port_out8(0x0002u, 0x20u);  // 0x2000 = 0x80 silence RAM
    a.port_out8(0x0003u, 0x0Fu);
    a.port_out8(0x0003u, 0x00u);
    a.port_out8(0x000Au, 0x01u);
    a.port_out8(0x022Cu, 0x14u);
    a.port_out8(0x022Cu, 0x0Fu);
    a.port_out8(0x022Cu, 0x00u);
    a.port_out8(0x022Cu, 0xD1u);  // DMA active & unpaused -> does NOT reset sample
    a.reset_peak_samples();
    a.advance_seconds(0.005);
    EXT_EQ(a.peak_sfx_sample(), 0);
    EXT_EQ(a.sb_irq_count(), 3u);

    // 3f. 0x80 silence DMA completion leaves no 1-frame residual spike.
    a.port_out8(0x022Cu, 0x10u);
    a.port_out8(0x022Cu, 0xE0u);  // non-0x80 prior sample
    a.port_out8(0x022Cu, 0x80u);  // 1-sample silence DMA
    a.port_out8(0x022Cu, 0x00u);
    a.port_out8(0x022Cu, 0x00u);
    a.reset_peak_samples();
    a.advance_seconds(0.010);
    EXT_EQ(a.peak_sfx_sample(), 0);
    EXT_EQ(a.sb_irq_count(), 4u);

    // 3g. prefill_silence() over dirty ring across 8192-frame wrap boundary,
    //     partial-headroom clamping, full-buffer early return, and thread-safe
    //     request_prefill_silence() (hotplug + drain_consumer() cancellation).
    {
      struct ConstSink final : MidiEventSink {
        void note_on(std::uint8_t, std::uint8_t, std::uint8_t) override {}
        void note_off(std::uint8_t, std::uint8_t, std::uint8_t) override {}
        void poly_pressure(std::uint8_t, std::uint8_t, std::uint8_t) override {}
        void control_change(std::uint8_t, std::uint8_t, std::uint8_t) override {}
        void program_change(std::uint8_t, std::uint8_t) override {}
        void channel_pressure(std::uint8_t, std::uint8_t) override {}
        void pitch_bend(std::uint8_t, std::uint16_t) override {}
        void gm_reset() override {}
        void all_sound_off() override {}
        void set_volume_percent(int) noexcept override {}
        void set_realtime_output_enabled(bool) noexcept override {}
        std::string_view backend_name() const noexcept override { return "Const"; }
        bool renders_to_mixer() const noexcept override { return true; }
        void render_stereo_f32(float* dst, std::uint32_t frames) override {
          for (std::uint32_t i = 0u; i < frames; ++i) {
            dst[static_cast<std::size_t>(i) * 2u + 0u] = 0.50f;
            dst[static_cast<std::size_t>(i) * 2u + 1u] = -0.50f;
          }
        }
      };

      MixedAudio p;
      p.attach_midi_synth(std::make_shared<ConstSink>());
      // Dirty ALL 8192 ring slots with non-zero +/-16383 samples and position
      // write_pos_ within 512 frames of the 8192 wrap boundary.
      std::vector<std::int16_t> scratch(4096u * 2u, 0);
      std::uint64_t total_pushed = 0u;
      while (total_pushed < MixedAudio::kRingFrames + 7680u) {
        const std::uint32_t before = p.buffered_frames();
        p.advance_seconds(0.050);  // 2205 frames
        const std::uint32_t after = p.buffered_frames();
        total_pushed += (after - before);
        p.pull_stereo_s16(scratch.data(), after);
      }
      // Fine-step until write_pos_ & kRingMask is in [7400, 7900] so a 2048-frame
      // prefill MUST wrap across index 8192 -> 0 on dirty non-zero ring slots!
      while ((p.total_rendered_frames() & MixedAudio::kRingMask) < 7400u ||
             (p.total_rendered_frames() & MixedAudio::kRingMask) > 7900u) {
        p.advance_seconds(256.0 / static_cast<double>(MixedAudio::kSampleRate));
        p.drain_consumer();
      }
      p.drain_consumer();
      EXT_EQ(p.buffered_frames(), 0u);
      p.prefill_silence(0u);
      EXT_EQ(p.buffered_frames(), 0u);
      p.set_output_enabled(false);
      p.prefill_silence(1024u);
      EXT_EQ(p.buffered_frames(), 0u);
      p.set_output_enabled(true);
      p.prefill_silence(2048u);
      EXT_EQ(p.buffered_frames(), 2048u);
      std::vector<std::int16_t> sil(2048u * 2u, 77);
      EXT_EQ(p.pull_stereo_s16(sil.data(), 2048u), 2048u);
      std::size_t non_zero = 0u;
      for (std::int16_t s : sil) {
        if (s != 0) ++non_zero;
      }
      EXT_EQ(non_zero, 0u);

      // Partial headroom preserves existing non-zero frames and clamps at
      // kMaxBufferedFrames; calling prefill_silence() when already full is a no-op.
      p.advance_seconds(100.0 / static_cast<double>(MixedAudio::kSampleRate));
      const std::uint32_t head_frames = p.buffered_frames();
      EXT_TRUE(head_frames >= 99u && head_frames <= 101u);
      p.prefill_silence(99999u);
      EXT_EQ(p.buffered_frames(), MixedAudio::kMaxBufferedFrames);
      p.prefill_silence(512u);  // early return when writable == 0
      EXT_EQ(p.buffered_frames(), MixedAudio::kMaxBufferedFrames);
      std::vector<std::int16_t> mix_out(MixedAudio::kMaxBufferedFrames * 2u, 77);
      EXT_EQ(p.pull_stereo_s16(mix_out.data(), MixedAudio::kMaxBufferedFrames),
             MixedAudio::kMaxBufferedFrames);
      EXT_EQ(mix_out[0], 16383);
      EXT_EQ(mix_out[1], -16383);
      std::size_t tail_non_zero = 0u;
      for (std::uint32_t i = head_frames; i < MixedAudio::kMaxBufferedFrames; ++i) {
        if (mix_out[static_cast<std::size_t>(i) * 2u + 0u] != 0 ||
            mix_out[static_cast<std::size_t>(i) * 2u + 1u] != 0) {
          ++tail_non_zero;
        }
      }
      EXT_EQ(tail_non_zero, 0u);

      // Thread-safe request_prefill_silence(): drain_consumer() cancels pending,
      // disabled output defers it, re-enabled render_frames() emits silence BEFORE
      // the live audio chunk (matching SdlHost::handle_audio_device_added()).
      p.drain_consumer();
      p.request_prefill_silence(2048u);
      p.drain_consumer();  // must clear pending_prefill_frames_
      p.advance_seconds(200.0 / static_cast<double>(MixedAudio::kSampleRate));
      EXT_EQ(p.buffered_frames(), 200u);
      p.drain_consumer();

      p.set_output_enabled(false);
      p.request_prefill_silence(2048u);
      p.advance_seconds(200.0 / static_cast<double>(MixedAudio::kSampleRate));
      EXT_EQ(p.buffered_frames(), 0u);  // output disabled -> pending preserved
      p.set_output_enabled(true);
      p.advance_seconds(200.0 / static_cast<double>(MixedAudio::kSampleRate));
      EXT_EQ(p.buffered_frames(), 2048u + 200u);
      std::vector<std::int16_t> hotplug_out((2048u + 200u) * 2u, 77);
      EXT_EQ(p.pull_stereo_s16(hotplug_out.data(), 2048u + 200u), 2048u + 200u);
      std::size_t prefill_non_zero = 0u;
      for (std::uint32_t i = 0u; i < 2048u; ++i) {
        if (hotplug_out[static_cast<std::size_t>(i) * 2u + 0u] != 0 ||
            hotplug_out[static_cast<std::size_t>(i) * 2u + 1u] != 0) {
          ++prefill_non_zero;
        }
      }
      EXT_EQ(prefill_non_zero, 0u);
      EXT_EQ(hotplug_out[2048u * 2u + 0u], 16383);
      EXT_EQ(hotplug_out[2048u * 2u + 1u], -16383);
      p.drain_consumer();
    }

    // 3h. Exact soft_limit_s16 verification (linear boundary +/-26214,
    //     compressed knee +/-0.90f -> +/-29081, above-rail +/-1.05f -> +/-31846,
    //     near-ceiling +/-1.19f -> 32763/-32764, exact rails +/-32767/-32768,
    //     asymmetric L/R) + OPL2-only fast path soft-limiting (ring + overflow tail).
    struct SoftKneeSink final : MidiEventSink {
      void note_on(std::uint8_t, std::uint8_t, std::uint8_t) override {}
      void note_off(std::uint8_t, std::uint8_t, std::uint8_t) override {}
      void poly_pressure(std::uint8_t, std::uint8_t, std::uint8_t) override {}
      void control_change(std::uint8_t, std::uint8_t, std::uint8_t) override {}
      void program_change(std::uint8_t, std::uint8_t) override {}
      void channel_pressure(std::uint8_t, std::uint8_t) override {}
      void pitch_bend(std::uint8_t, std::uint16_t) override {}
      void gm_reset() override {}
      void all_sound_off() override {}
      void set_volume_percent(int) noexcept override {}
      void set_realtime_output_enabled(bool) noexcept override {}
      std::string_view backend_name() const noexcept override { return "Knee"; }
      bool renders_to_mixer() const noexcept override { return true; }
      void render_stereo_f32(float* dst, std::uint32_t frames) override {
        constexpr float kKneeF = 26214.5f / 32767.0f;
        for (std::uint32_t i = 0u; i < frames; ++i) {
          const std::size_t o = static_cast<std::size_t>(i) * 2u;
          switch (i % 6u) {
            case 0u: dst[o] =  kKneeF; dst[o + 1u] = -kKneeF; break;
            case 1u: dst[o] =  0.90f;  dst[o + 1u] = -0.90f;  break;
            case 2u: dst[o] =  1.05f;  dst[o + 1u] = -1.05f;  break;
            case 3u: dst[o] =  1.19f;  dst[o + 1u] = -1.19f;  break;
            case 4u: dst[o] =  2.00f;  dst[o + 1u] = -2.00f;  break;
            default: dst[o] = -0.50f;  dst[o + 1u] =  0.50f;  break;
          }
        }
      }
    };
    MixedAudio lim;
    lim.attach_midi_synth(std::make_shared<SoftKneeSink>());
    lim.advance_seconds(0.005);
    std::vector<std::int16_t> out(12u * 2u, 0);
    EXT_EQ(lim.pull_stereo_s16(out.data(), 12u), 12u);
    EXT_EQ(out[0], 26214);   // +linear knee boundary exact
    EXT_EQ(out[1], -26214);  // -linear knee boundary exact
    EXT_EQ(out[2], 29081);   // +0.90f (29490) compressed below raw input
    EXT_EQ(out[3], -29081);  // -0.90f (-29490) compressed above raw input
    EXT_EQ(out[4], 31846);   // +1.05f (34405) soft-limited below +32767 rail
    EXT_EQ(out[5], -31846);  // -1.05f (-34405) soft-limited above -32768 rail
    EXT_EQ(out[6], 32763);   // +1.19f (38992) near positive ceiling
    EXT_EQ(out[7], -32764);  // -1.19f (-38992) near negative ceiling
    EXT_EQ(out[8], 32767);   // +2.00f exact positive rail
    EXT_EQ(out[9], -32768);  // -2.00f exact negative rail
    EXT_EQ(out[10], -16383); // -0.50f linear pass-through
    EXT_EQ(out[11], 16383);  // +0.50f linear pass-through

    // OPL2-only fast path (run_opl && !has_sfx && !opl3_active && !has_midi):
    // key on all 9 channels at full additive volume so pre-limiter OPL2 peak
    // exceeds 26214 and exercises soft_limit_s16 in both ring-write and tail loops.
    {
      MixedAudio opl_fast;
      auto opl_w = [&](std::uint8_t reg, std::uint8_t val) {
        opl_fast.port_out8(0x0388u, reg);
        opl_fast.port_out8(0x0389u, val);
      };
      constexpr std::uint8_t kModOff[9] = {0x00, 0x01, 0x02, 0x08, 0x09,
                                           0x0A, 0x10, 0x11, 0x12};
      constexpr std::uint8_t kCarOff[9] = {0x03, 0x04, 0x05, 0x0B, 0x0C,
                                           0x0D, 0x13, 0x14, 0x15};
      for (int ch = 0; ch < 9; ++ch) {
        opl_w(static_cast<std::uint8_t>(0x20u + kModOff[ch]), 0x21u);  // sustained MULT=1
        opl_w(static_cast<std::uint8_t>(0x40u + kModOff[ch]), 0x00u);  // max volume
        opl_w(static_cast<std::uint8_t>(0x60u + kModOff[ch]), 0xF0u);  // instant attack
        opl_w(static_cast<std::uint8_t>(0x80u + kModOff[ch]), 0x00u);  // max sustain
        opl_w(static_cast<std::uint8_t>(0x20u + kCarOff[ch]), 0x21u);
        opl_w(static_cast<std::uint8_t>(0x40u + kCarOff[ch]), 0x00u);
        opl_w(static_cast<std::uint8_t>(0x60u + kCarOff[ch]), 0xF0u);
        opl_w(static_cast<std::uint8_t>(0x80u + kCarOff[ch]), 0x00u);
        opl_w(static_cast<std::uint8_t>(0xC0u + ch), 0x01u);  // additive
        opl_w(static_cast<std::uint8_t>(0xA0u + ch), 0x98u);
        opl_w(static_cast<std::uint8_t>(0xB0u + ch), 0x31u);  // key on
      }
      opl_fast.advance_seconds(0.020);
      EXT_TRUE(opl_fast.peak_music_sample() > 26214);
      EXT_TRUE(opl_fast.peak_abs_sample() < opl_fast.peak_music_sample());
      EXT_TRUE(opl_fast.peak_abs_sample() <= 32768);
      std::vector<std::int16_t> opl_pcm(64u * 2u, 0);
      EXT_EQ(opl_fast.pull_stereo_s16(opl_pcm.data(), 64u), 64u);
      for (std::size_t i = 0u; i < 64u; ++i) {
        EXT_EQ(opl_pcm[i * 2u + 0u], opl_pcm[i * 2u + 1u]);  // mono L == R
      }
      // Exercise ring-full / headless overflow tail in OPL2 fast path.
      opl_fast.set_output_enabled(false);
      opl_fast.reset_peak_samples();
      opl_fast.advance_seconds(0.020);
      EXT_TRUE(opl_fast.peak_music_sample() > 26214);
      EXT_TRUE(opl_fast.peak_abs_sample() < opl_fast.peak_music_sample());
    }
  }

  // 4. Sample-accurate PIT-to-audio phase synchronization: 100 Hz PIT IRQ 0
  //    running inside 60 Hz host frames must space audio ticks by 441 +/- 2
  //    samples (10.0 ms) instead of oscillating +/-6.67 ms (+/-294 samples).
  {
    ExtTempDir td("pal_pit_audio_sync");
    const auto gdir = td.path / "game";
    const auto sdir = td.path / "save";
    std::filesystem::create_directories(gdir);
    std::filesystem::create_directories(sdir);

    std::vector<std::uint8_t> com(0x61u, 0x90u);
    const std::uint8_t main_code[] = {
        0xFAu,                                // cli
        0xBAu, 0x2Cu, 0x02u,                  // mov dx, 0x022C
        0xB0u, 0xD1u,                         // mov al, 0xD1 (SB speaker on)
        0xEEu,                                // out dx, al
        0x31u, 0xC0u,                         // xor ax, ax
        0x8Eu, 0xC0u,                         // mov es, ax
        0x26u, 0xC7u, 0x06u, 0x20u, 0x00u, 0x40u, 0x01u,  // es:[0020] = 0140h
        0x26u, 0x8Cu, 0x0Eu, 0x22u, 0x00u,    // es:[0022] = cs
        0xB0u, 0x36u, 0xE6u, 0x43u,           // PIT ch0 mode 3
        0xB0u, 0x9Cu, 0xE6u, 0x40u,           // div lo = 0x9C (11932 = 100 Hz)
        0xB0u, 0x2Eu, 0xE6u, 0x40u,           // div hi = 0x2E
        0xFBu,                                // sti
        0xEBu, 0xFEu,                         // jmp $
    };
    const std::uint8_t isr_code[] = {
        0x50u, 0x52u,                         // push ax; push dx
        0xBAu, 0x2Cu, 0x02u,                  // mov dx, 0x022C
        0xB0u, 0x10u, 0xEEu,                  // Direct DAC command 0x10
        0x2Eu, 0x80u, 0x36u, 0x60u, 0x01u, 0xC0u,  // xor byte cs:[0160h], 0xC0
        0x2Eu, 0xA0u, 0x60u, 0x01u,           // mov al, cs:[0160h]
        0xEEu,                                // out dx, al (0xE0 / 0x20 spike)
        0xB0u, 0x20u, 0xE6u, 0x20u,           // PIC EOI
        0x5Au, 0x58u, 0xCFu,                  // pop dx; pop ax; iret
    };
    std::memcpy(com.data() + 0x00u, main_code, sizeof(main_code));
    std::memcpy(com.data() + 0x40u, isr_code, sizeof(isr_code));
    com[0x60u] = 0x20u;
    ext_write_bytes(gdir / "PITSYNC.COM", com);

    MachineConfig cfg;
    cfg.game_dir = gdir;
    cfg.save_dir = sdir;
    cfg.exe_name = "PITSYNC.COM";
    cfg.deterministic = true;
    X86Machine m(cfg);
    EXT_TRUE(m.boot("PITSYNC.COM"));

    std::vector<std::int16_t> pcm;
    std::vector<std::int16_t> tmp(MixedAudio::kMaxBufferedFrames * 2u);
    for (int f = 0; f < 12; ++f) {
      m.run_frame(1.0 / 60.0, 0.005);
      const std::uint32_t avail = m.audio().buffered_frames();
      EXT_TRUE(avail <= MixedAudio::kMaxBufferedFrames);
      if (avail > 0u) {
        m.audio().pull_stereo_s16(tmp.data(), avail);
        for (std::uint32_t i = 0u; i < avail; ++i) {
          pcm.push_back(tmp[static_cast<std::size_t>(i) * 2u]);
        }
      }
    }

    // Locate each Direct DAC spike onset (0 -> |s| >= 10000), verify count,
    // exact alternating +/-14400 polarity, and 441 +/- 2 sample spacing.
    std::vector<std::size_t> ticks;
    for (std::size_t i = 1u; i < pcm.size(); ++i) {
      if (std::abs(pcm[i]) >= 10000 && std::abs(pcm[i - 1u]) < 1000) {
        ticks.push_back(i);
      }
    }
    EXT_TRUE(ticks.size() >= 18u);
    for (std::size_t i = 0u; i < ticks.size(); ++i) {
      const std::int16_t expected_spike =
          ((i & 1u) == 0u) ? static_cast<std::int16_t>(14400)
                           : static_cast<std::int16_t>(-14400);
      EXT_EQ(pcm[ticks[i]], expected_spike);
      if (i > 0u) {
        const int gap = static_cast<int>(ticks[i] - ticks[i - 1u]);
        EXT_TRUE(std::abs(gap - 441) <= 2);
      }
    }
  }
}

void test_fast_travel() {
  using namespace pal;

  // 1. Curated landmarks, slug normalization, warp spec parser, tile math,
  //    MKF chunk validation, and synthetic SSS.MKF Tier 1/2/3 mining.
  {
    const auto lms = FastTravelCatalog::curated_landmarks();
    EXT_EQ(lms.size(), 32u);
    std::unordered_set<std::string> slugs;
    for (const FastTravelLandmark& lm : lms) {
      EXT_TRUE(!lm.slug.empty() && !lm.name.empty());
      EXT_TRUE(lm.scene_id >= 1u && lm.scene_id <= FastTravelCatalog::kMaxSceneId);
      EXT_TRUE(lm.tile_x <= 63u && lm.tile_y <= 127u && lm.half_h <= 1u);
      EXT_TRUE(slugs.insert(std::string(lm.slug)).second);
    }

    EXT_EQ(travel_category_name(TravelCategory::All), "All");
    EXT_EQ(travel_category_name(TravelCategory::Towns), "Towns");
    EXT_EQ(travel_category_name(TravelCategory::Dungeons), "Dungeons");
    EXT_EQ(travel_category_name(TravelCategory::Story), "Story");
    EXT_EQ(travel_category_name(TravelCategory::AllScenes), "All Scenes");

    const auto* lm_sz = FastTravelCatalog::find_landmark_by_slug("SUZHOU");
    EXT_TRUE(lm_sz != nullptr && lm_sz->scene_id == 23u);
    const auto* lm_ldt =
        FastTravelCatalog::find_landmark_by_slug("lock_demon tower");
    EXT_TRUE(lm_ldt != nullptr && lm_ldt->scene_id == 147u);
    EXT_TRUE(FastTravelCatalog::find_landmark_by_slug("") == nullptr);
    EXT_TRUE(FastTravelCatalog::find_landmark_by_slug("unknown-place") ==
             nullptr);
    EXT_TRUE(FastTravelCatalog::find_landmark_by_scene(23u) != nullptr);
    EXT_TRUE(FastTravelCatalog::find_landmark_by_scene(299u) == nullptr);

    WarpRequest req{};
    std::string err;
    EXT_TRUE(FastTravelCatalog::parse_warp_spec("  suzhou  ", req, &err));
    EXT_EQ(req.scene_id, 23u);
    EXT_TRUE(!req.has_explicit_pos && req.valid());

    // Boundary valid specs: min/max scene IDs and min/max tile coords + half_h.
    EXT_TRUE(FastTravelCatalog::parse_warp_spec("1", req, &err));
    EXT_EQ(req.scene_id, 1u);
    EXT_TRUE(!req.has_explicit_pos);
    EXT_TRUE(FastTravelCatalog::parse_warp_spec("293", req, &err));
    EXT_EQ(req.scene_id, 293u);
    EXT_TRUE(FastTravelCatalog::parse_warp_spec("suzhou:0,0,0", req, &err));
    EXT_EQ(req.scene_id, 23u);
    EXT_TRUE(req.has_explicit_pos);
    EXT_EQ(req.tile_x, 0u);
    EXT_EQ(req.tile_y, 0u);
    EXT_EQ(req.half_h, 0u);
    EXT_TRUE(FastTravelCatalog::parse_warp_spec("suzhou:63,127,1", req, &err));
    EXT_EQ(req.scene_id, 23u);
    EXT_TRUE(req.has_explicit_pos);
    EXT_EQ(req.tile_x, 63u);
    EXT_EQ(req.tile_y, 127u);
    EXT_EQ(req.half_h, 1u);

    EXT_TRUE(FastTravelCatalog::parse_warp_spec("181:24,48", req, &err));
    EXT_EQ(req.scene_id, 181u);
    EXT_TRUE(req.has_explicit_pos);
    EXT_EQ(req.tile_x, 24u);
    EXT_EQ(req.tile_y, 48u);
    EXT_EQ(req.half_h, 0u);

    EXT_TRUE(
        FastTravelCatalog::parse_warp_spec("lock_demon_tower:15,33,1", req, &err));
    EXT_EQ(req.scene_id, 147u);
    EXT_TRUE(req.has_explicit_pos);
    EXT_EQ(req.tile_x, 15u);
    EXT_EQ(req.tile_y, 33u);
    EXT_EQ(req.half_h, 1u);

    // Invalid specs (incl. trailing comma & empty dest) MUST leave `out` unmodified!
    const WarpRequest saved_req = req;
    for (const char* bad : {"", "   ", "0", "294", "999", "not-a-slug",
                            "suzhou:", ":10,20", "suzhou:10", "suzhou:10,20,",
                            "suzhou:10,20, ", "suzhou:64,10", "suzhou:10,128",
                            "suzhou:10,20,2", "suzhou:10,20,0,1", "suzhou:a,b"}) {
      err.clear();
      EXT_TRUE(!FastTravelCatalog::parse_warp_spec(bad, req, &err));
      EXT_TRUE(!err.empty());
      EXT_TRUE(req == saved_req);
    }

    // Tile <-> safe world pixel clamping preserving isometric half-tile parity.
    std::uint16_t px = 0u, py = 0u;
    std::uint8_t tx = 0u, ty = 0u, th = 0u;
    FastTravelCatalog::tile_to_safe_world_pixels(0u, 0u, 0u, px, py);
    EXT_EQ(px, 160u);
    EXT_EQ(py, 112u);
    FastTravelCatalog::tile_to_safe_world_pixels(0u, 0u, 1u, px, py);
    EXT_EQ(px, 176u);
    EXT_EQ(py, 120u);
    FastTravelCatalog::world_pixels_to_tile(px, py, tx, ty, th);
    EXT_EQ(th, 1u);
    FastTravelCatalog::tile_to_safe_world_pixels(63u, 127u, 0u, px, py);
    EXT_EQ(px, 1856u);
    EXT_EQ(py, 1952u);
    FastTravelCatalog::world_pixels_to_tile(px, py, tx, ty, th);
    EXT_EQ(th, 0u);
    FastTravelCatalog::tile_to_safe_world_pixels(63u, 127u, 1u, px, py);
    EXT_EQ(px, 1840u);
    EXT_EQ(py, 1944u);
    EXT_EQ((px / 16u) & 1u, 1u);
    EXT_EQ((py / 8u) & 1u, 1u);
    FastTravelCatalog::world_pixels_to_tile(px, py, tx, ty, th);
    EXT_EQ(th, 1u);

    FastTravelCatalog::tile_to_safe_world_pixels(36u, 52u, 1u, px, py);
    EXT_EQ(px, static_cast<std::uint16_t>(36u * 32u + 16u));
    EXT_EQ(py, static_cast<std::uint16_t>(52u * 16u + 8u));
    FastTravelCatalog::world_pixels_to_tile(px, py, tx, ty, th);
    EXT_EQ(tx, 36u);
    EXT_EQ(ty, 52u);
    EXT_EQ(th, 1u);
    FastTravelCatalog::world_pixels_to_tile(36u * 32u, 52u * 16u, tx, ty, th);
    EXT_EQ(tx, 36u);
    EXT_EQ(ty, 52u);
    EXT_EQ(th, 0u);
  }

  const std::vector<std::uint8_t> synth_sss = ext_build_synth_sss_mkf();

  // Malformed SSS.MKF cases (truncated, bad table0, begin<table0, begin>end,
  // end>size, sc_total<2, scr_total==0) gracefully fall back to curated landmarks.
  {
    auto make_raw_hdr = [](std::initializer_list<std::uint32_t> offs,
                           std::size_t total_size) {
      std::vector<std::uint8_t> buf(total_size, 0u);
      std::size_t i = 0u;
      for (std::uint32_t v : offs) {
        if ((i + 1u) * 4u <= buf.size()) {
          util::write_le32(buf.data() + i * 4u, v);
        }
        ++i;
      }
      return buf;
    };
    const std::vector<std::vector<std::uint8_t>> bad_mkfs = {
        {1u, 2u, 3u},                                              // truncated
        make_raw_hdr({4u, 8u, 12u, 16u, 20u, 24u}, 32u),           // table0 < hdr_need
        make_raw_hdr({999u, 999u, 999u, 999u, 999u, 999u}, 32u),   // table0 > size
        make_raw_hdr({24u, 16u, 32u, 32u, 32u, 40u}, 48u),         // begin < table0
        make_raw_hdr({24u, 40u, 32u, 40u, 40u, 48u}, 48u),         // begin > end
        make_raw_hdr({24u, 24u, 24u, 24u, 24u, 999u}, 48u),        // end > size
        ext_make_mkf({{}, std::vector<std::uint8_t>(8u, 0u), {}, {},
                      std::vector<std::uint8_t>(8u, 0u)}),         // sc_total < 2
        ext_make_mkf({{}, std::vector<std::uint8_t>(16u, 0u), {}, {},
                      {}}),                                        // scr_total == 0
    };
    for (const auto& bad_mkf : bad_mkfs) {
      const auto fallback = FastTravelCatalog::build_from_sss(bad_mkf);
      EXT_TRUE(fallback && !fallback->has_sss_data());
      EXT_EQ(fallback->playable_scene_count(), 32u);
      EXT_TRUE(fallback->is_valid_scene(23u));
      EXT_TRUE(!fallback->is_valid_scene(0u));
      EXT_TRUE(!fallback->is_valid_scene(294u));
    }
  }

  const auto synth_cat = FastTravelCatalog::build_from_sss(synth_sss);
  EXT_TRUE(synth_cat && synth_cat->has_sss_data());
  EXT_EQ(synth_cat->playable_scene_count(), 23u);
  EXT_TRUE(!synth_cat->is_valid_scene(20u));
  EXT_TRUE(synth_cat->is_valid_scene(23u));
  {
    const auto sp1 = synth_cat->resolve_scene(1u);
    EXT_TRUE(sp1.valid && sp1.map_id == 12u && sp1.has_enter_script);
    EXT_EQ(sp1.tile_x, 41u);
    EXT_EQ(sp1.tile_y, 18u);

    const auto sp8 = synth_cat->resolve_scene(8u);  // empty event slice [0,0)
    EXT_TRUE(sp8.valid);
    EXT_EQ(sp8.tile_x, 32u);
    EXT_EQ(sp8.tile_y, 64u);

    const auto sp9 = synth_cat->resolve_scene(9u);  // Tier 2 min clamp
    EXT_TRUE(sp9.valid);
    EXT_EQ(sp9.tile_x, 5u);
    EXT_EQ(sp9.tile_y, 7u);
    EXT_EQ(sp9.half_h, 0u);

    const auto sp10 = synth_cat->resolve_scene(10u);
    EXT_TRUE(sp10.valid);
    EXT_EQ(sp10.tile_x, 25u);
    EXT_EQ(sp10.tile_y, 44u);
    EXT_EQ(sp10.half_h, 1u);
    EXT_EQ(sp10.music_id, 42u);

    const auto sp12 = synth_cat->resolve_scene(12u);
    EXT_TRUE(sp12.valid);
    EXT_EQ(sp12.tile_x, 28u);
    EXT_EQ(sp12.tile_y, 56u);
    EXT_EQ(sp12.music_id, 0u);  // Backward PlayMusic before 0x0059 not mined

    const auto sp13 = synth_cat->resolve_scene(13u);  // Tier 2 max clamp (h=1)
    EXT_TRUE(sp13.valid);
    EXT_EQ(sp13.tile_x, 57u);
    EXT_EQ(sp13.tile_y, 121u);
    EXT_EQ(sp13.half_h, 1u);

    const auto sp14 = synth_cat->resolve_scene(14u);
    EXT_TRUE(sp14.valid && sp14.has_enter_script);
    EXT_EQ(sp14.tile_x, 30u);
    EXT_EQ(sp14.tile_y, 60u);
    EXT_EQ(sp14.half_h, 1u);
    EXT_EQ(sp14.music_id, 49u);

    const auto sp15 = synth_cat->resolve_scene(15u);  // Tier 3 max clamp (h=1)
    EXT_TRUE(sp15.valid);
    EXT_EQ(sp15.tile_x, 57u);
    EXT_EQ(sp15.tile_y, 121u);
    EXT_EQ(sp15.half_h, 1u);

    const auto sp17 = synth_cat->resolve_scene(17u);  // Tier 3 min clamp (h=1)
    EXT_TRUE(sp17.valid);
    EXT_EQ(sp17.tile_x, 5u);
    EXT_EQ(sp17.tile_y, 7u);
    EXT_EQ(sp17.half_h, 1u);

    const auto sp18 = synth_cat->resolve_scene(18u);  // skips invalid ev 2,3 -> ev 4
    EXT_TRUE(sp18.valid);
    EXT_EQ(sp18.tile_x, 20u);
    EXT_EQ(sp18.tile_y, 30u);
    EXT_EQ(sp18.half_h, 0u);

    const auto sp19 = synth_cat->resolve_scene(19u);  // all-invalid ev -> center fallback
    EXT_TRUE(sp19.valid);
    EXT_EQ(sp19.tile_x, 32u);
    EXT_EQ(sp19.tile_y, 64u);

    const auto sp_inv = synth_cat->resolve_scene(299u);
    EXT_TRUE(!sp_inv.valid);
  }

  // 2. FastTravelOverlay pure-CPU UI state machine & 640x400 ARGB renderer:
  //    exact-match sort, user_navigated_ direct-jump alignment, ClearFilter,
  //    filter reset on warp, set_catalog(nullptr), unplayable "20", wraparound.
  {
    FastTravelOverlay ov;
    EXT_TRUE(!ov.visible());
    EXT_EQ(ov.handle_key(TravelOverlayKey::Down).action,
           TravelOverlayAction::None);

    // set_catalog(nullptr) safely restores default 32 curated landmarks.
    ov.set_catalog(nullptr);
    EXT_EQ(ov.visible_entry_count(), 32u);

    auto has_color_in_rect = [&](const std::vector<std::uint32_t>& px, int x0,
                                 int y0, int x1, int y1, std::uint32_t col) {
      for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
          if (px[static_cast<std::size_t>(y) * FastTravelOverlay::kWidth +
                 static_cast<std::size_t>(x)] == col) {
            return true;
          }
        }
      }
      return false;
    };
    auto type_str = [&](std::string_view s) {
      for (char c : s) {
        EXT_EQ(ov.handle_key(TravelOverlayKey::Char, c).action,
               TravelOverlayAction::Redraw);
      }
    };

    // Curated-landmark header (`lm != nullptr`): Scene #1 Yuhang Inn.
    HostStatus st{};
    st.current_scene = 1u;
    st.current_tile_x = 41u;
    st.current_tile_y = 18u;
    st.in_overworld = true;
    ov.open(st);
    EXT_TRUE(ov.visible() && ov.dirty());
    (void)ov.pixels();

    // Exact scene-ID partition + direct-jump preview alignment:
    // Typing "11" matches #211 (Towns, index 13) and #11 (Dungeons, index 14).
    // Exact match #11 MUST sort to index 0, show green direct-jump preview before
    // Enter, and warp to #11 (clearing filter on warp).
    type_str("11");
    EXT_EQ(ov.visible_entry_count(), 2u);
    EXT_EQ(ov.selected_index(), 0);
    EXT_TRUE(has_color_in_rect(ov.pixels(), 390, 75, 600, 97, 0xFF7BE88Au));
    const auto jump11 = ov.handle_key(TravelOverlayKey::Enter);
    EXT_EQ(jump11.action, TravelOverlayAction::Warp);
    EXT_EQ(jump11.warp.scene_id, 11u);
    EXT_TRUE(!jump11.warp.has_explicit_pos);
    EXT_TRUE(ov.filter_text().empty());
    EXT_EQ(ov.selected_index(), 0);
    EXT_TRUE(!ov.visible());

    // Re-open, type "11", arrow Down (`user_navigated_ == true`) to #211:
    // green direct-jump preview MUST disappear and Enter MUST warp to #211!
    ov.open(st);
    type_str("11");
    EXT_EQ(ov.handle_key(TravelOverlayKey::Down).action,
           TravelOverlayAction::Redraw);
    EXT_EQ(ov.selected_index(), 1);
    EXT_TRUE(!has_color_in_rect(ov.pixels(), 390, 75, 600, 97, 0xFF7BE88Au));
    const auto jump211 = ov.handle_key(TravelOverlayKey::Enter);
    EXT_EQ(jump211.action, TravelOverlayAction::Warp);
    EXT_EQ(jump211.warp.scene_id, 211u);
    EXT_TRUE(ov.filter_text().empty());

    // Exact slug partition: "yuhang" (#4) sorts ahead of "yuhang-inn" (#1).
    ov.open(st);
    type_str("yuhang");
    EXT_EQ(ov.visible_entry_count(), 2u);
    const auto jump_yh = ov.handle_key(TravelOverlayKey::Enter);
    EXT_EQ(jump_yh.action, TravelOverlayAction::Warp);
    EXT_EQ(jump_yh.warp.scene_id, 4u);
    ov.open(st);
    type_str("yuhang");
    EXT_EQ(ov.handle_key(TravelOverlayKey::Down).action,
           TravelOverlayAction::Redraw);
    const auto jump_inn = ov.handle_key(TravelOverlayKey::Enter);
    EXT_EQ(jump_inn.action, TravelOverlayAction::Warp);
    EXT_EQ(jump_inn.warp.scene_id, 1u);

    // ClearFilter (Ctrl+U), Backspace on empty, invalid chars, kMaxFilterLen cap,
    // Up/Down wraparound, and no-op navigation return None.
    ov.open(st);
    EXT_EQ(ov.handle_key(TravelOverlayKey::ClearFilter).action,
           TravelOverlayAction::None);
    EXT_EQ(ov.handle_key(TravelOverlayKey::Backspace).action,
           TravelOverlayAction::None);
    for (char bad_ch : {'!', '@', '/', '\n', static_cast<char>(0xFF)}) {
      EXT_EQ(ov.handle_key(TravelOverlayKey::Char, bad_ch).action,
             TravelOverlayAction::None);
    }
    EXT_TRUE(ov.filter_text().empty());
    for (std::size_t i = 0u; i < FastTravelOverlay::kMaxFilterLen; ++i) {
      EXT_EQ(ov.handle_key(TravelOverlayKey::Char, 'a').action,
             TravelOverlayAction::Redraw);
    }
    EXT_EQ(ov.filter_text().size(), FastTravelOverlay::kMaxFilterLen);
    EXT_EQ(ov.handle_key(TravelOverlayKey::Char, 'b').action,
           TravelOverlayAction::None);
    EXT_EQ(ov.handle_key(TravelOverlayKey::ClearFilter).action,
           TravelOverlayAction::Redraw);
    EXT_TRUE(ov.filter_text().empty());
    EXT_EQ(ov.visible_entry_count(), 32u);

    // Wraparound: Up from 0 -> 31, Down from 31 -> 0; Home at 0 after nav -> None.
    EXT_EQ(ov.handle_key(TravelOverlayKey::Up).action,
           TravelOverlayAction::Redraw);
    EXT_EQ(ov.selected_index(), 31);
    EXT_EQ(ov.handle_key(TravelOverlayKey::Down).action,
           TravelOverlayAction::Redraw);
    EXT_EQ(ov.selected_index(), 0);
    EXT_EQ(ov.handle_key(TravelOverlayKey::Home).action,
           TravelOverlayAction::None);

    // Switch to synthetic SSS catalog: non-overworld banner, status updates,
    // AllScenes scrolling, unplayable "20", highlighted row with EnterScript,
    // and direct jump with explicit coordinates.
    ov.set_catalog(synth_cat);
    st.in_overworld = false;
    ov.open(st);
    const auto& px0 = ov.pixels();
    EXT_EQ(px0.size(), static_cast<std::size_t>(FastTravelOverlay::kWidth *
                                                FastTravelOverlay::kHeight));
    EXT_TRUE(!ov.dirty());
    bool has_alpha_panel = false;
    bool has_bright_text = false;
    for (std::uint32_t c : px0) {
      if ((c >> 24) > 0x80u && (c >> 24) < 0xFFu) has_alpha_panel = true;
      if ((c & 0x00FFFFFFu) > 0x00C0C0C0u) has_bright_text = true;
    }
    EXT_TRUE(has_alpha_panel && has_bright_text);

    ov.update_status(st);
    EXT_TRUE(!ov.dirty());
    st.in_overworld = true;
    st.current_scene = 10u;  // Non-curated header branch
    ov.update_status(st);
    EXT_TRUE(ov.dirty());
    (void)ov.pixels();

    EXT_EQ(ov.handle_key(TravelOverlayKey::Tab).action,
           TravelOverlayAction::Redraw);
    EXT_EQ(ov.category(), TravelCategory::Towns);
    ov.handle_key(TravelOverlayKey::Right);
    EXT_EQ(ov.category(), TravelCategory::Dungeons);
    ov.handle_key(TravelOverlayKey::Right);
    EXT_EQ(ov.category(), TravelCategory::Story);
    ov.handle_key(TravelOverlayKey::Right);
    EXT_EQ(ov.category(), TravelCategory::AllScenes);
    EXT_EQ(ov.visible_entry_count(), 23u);
    ov.handle_key(TravelOverlayKey::End);
    EXT_EQ(ov.selected_index(), 22);
    (void)ov.pixels();  // Exercises scrollbar + scrolled list rendering
    ov.handle_key(TravelOverlayKey::PageUp);
    ov.handle_key(TravelOverlayKey::PageDown);
    ov.handle_key(TravelOverlayKey::Home);
    EXT_EQ(ov.selected_index(), 0);
    ov.handle_key(TravelOverlayKey::ShiftTab);
    ov.handle_key(TravelOverlayKey::Left);
    ov.handle_key(TravelOverlayKey::Left);
    ov.handle_key(TravelOverlayKey::Left);
    EXT_EQ(ov.category(), TravelCategory::All);
    ov.handle_key(TravelOverlayKey::Left);  // Wraps to AllScenes
    EXT_EQ(ov.category(), TravelCategory::AllScenes);
    ov.handle_key(TravelOverlayKey::Right);  // Wraps to All
    EXT_EQ(ov.category(), TravelCategory::All);

    // Empty-list navigation must return None cleanly.
    type_str("zzz");
    EXT_EQ(ov.visible_entry_count(), 0u);
    (void)ov.pixels();
    for (TravelOverlayKey k : {TravelOverlayKey::Up, TravelOverlayKey::Down,
                               TravelOverlayKey::PageUp,
                               TravelOverlayKey::PageDown,
                               TravelOverlayKey::Home, TravelOverlayKey::End}) {
      EXT_EQ(ov.handle_key(k).action, TravelOverlayAction::None);
    }
    EXT_EQ(ov.handle_key(TravelOverlayKey::Enter).action,
           TravelOverlayAction::Redraw);
    EXT_EQ(ov.handle_key(TravelOverlayKey::ClearFilter).action,
           TravelOverlayAction::Redraw);

    // Unplayable scene "20" -> renders red error status ("has no playable map").
    type_str("20");
    EXT_EQ(ov.handle_key(TravelOverlayKey::Enter).action,
           TravelOverlayAction::Redraw);
    EXT_TRUE(ov.visible());
    EXT_TRUE(has_color_in_rect(ov.pixels(), 30, 330, 600, 350, 0xFFFF7A7Au));
    EXT_EQ(ov.handle_key(TravelOverlayKey::ClearFilter).action,
           TravelOverlayAction::Redraw);

    // Invalid direct scene ID "999" -> renders red error status.
    type_str("999");
    EXT_EQ(ov.handle_key(TravelOverlayKey::Enter).action,
           TravelOverlayAction::Redraw);
    EXT_TRUE(has_color_in_rect(ov.pixels(), 30, 330, 600, 350, 0xFFFF7A7Au));
    EXT_EQ(ov.handle_key(TravelOverlayKey::ClearFilter).action,
           TravelOverlayAction::Redraw);

    // Highlighted row Enter with run_enter_script == true.
    EXT_TRUE(!ov.run_enter_script());
    ov.handle_key(TravelOverlayKey::ToggleMode);
    EXT_TRUE(ov.run_enter_script());
    (void)ov.pixels();
    const auto row_enter_res = ov.handle_key(TravelOverlayKey::Enter);
    EXT_EQ(row_enter_res.action, TravelOverlayAction::Warp);
    EXT_TRUE(row_enter_res.warp.run_enter_script);
    EXT_TRUE(!row_enter_res.warp.has_explicit_pos);
    EXT_TRUE(!ov.visible());

    // Direct jump spec with explicit coordinates: "10:20,30,1" (preview + warp).
    ov.open(st);
    ov.handle_key(TravelOverlayKey::ToggleMode);
    EXT_TRUE(!ov.run_enter_script());
    type_str("10:20,30,1");
    EXT_TRUE(has_color_in_rect(ov.pixels(), 390, 75, 600, 97, 0xFF7BE88Au));
    const auto direct_res = ov.handle_key(TravelOverlayKey::Enter);
    EXT_EQ(direct_res.action, TravelOverlayAction::Warp);
    EXT_EQ(direct_res.warp.scene_id, 10u);
    EXT_TRUE(direct_res.warp.has_explicit_pos);
    EXT_EQ(direct_res.warp.tile_x, 20u);
    EXT_EQ(direct_res.warp.tile_y, 30u);
    EXT_EQ(direct_res.warp.half_h, 1u);
    EXT_TRUE(!direct_res.warp.run_enter_script);
    EXT_TRUE(ov.filter_text().empty());

    // Re-open and verify Escape closes.
    ov.open(st);
    EXT_TRUE(ov.visible());
    EXT_EQ(ov.handle_key(TravelOverlayKey::Escape).action,
           TravelOverlayAction::Close);
    EXT_TRUE(!ov.visible());
  }

  // 3. Synthetic X86Machine INT 0xFB overworld hook (PAL!.EXE & PALS!.EXE),
  //    one-shot scan guard, boot() initial_warp + reboot reset, 1536B/768B/no-PAT
  //    daylight + DAC + fScreenFadedOut restore, wLayer*8, reload_flags deferral,
  //    time-based in_overworld() expiry, EFLAGS SF/ZF/PF, and synchronized
  //    EmuThread pause/unpause + MixedAudio::silence_midi() + concurrent consumer.
  {
    ExtTempDir td("pal_fast_travel_hook");
    const auto gdir = td.path / "game";
    const auto sdir = td.path / "save";
    std::filesystem::create_directories(gdir);
    std::filesystem::create_directories(sdir);

    ext_write_bytes(gdir / "SSS.MKF", synth_sss);
    // Synthetic PAT.MKF with chunk 0 = 1536B (768B day 0x32 + 768B night 0x14).
    std::vector<std::uint8_t> day_night_pal(1536u, 0x32u);
    std::fill(day_night_pal.begin() + 768, day_night_pal.end(), 0x14u);
    ext_write_bytes(gdir / "PAT.MKF", ext_make_mkf({day_night_pal}));
    ext_write_bytes(gdir / "OVERW.COM",
                    ext_build_synth_overworld_com(/*pals_layout=*/false));
    ext_write_bytes(gdir / "OVERWS.COM",
                    ext_build_synth_overworld_com(/*pals_layout=*/true));
    ext_write_bytes(gdir / "NOSIG.COM",
                    ext_build_synth_overworld_com(/*pals_layout=*/false,
                                                  /*include_sig=*/false));

    constexpr std::uint32_t kDsBase = 0x30000u;
    constexpr std::uint16_t kAuxSeg = 0x4000u;
    constexpr std::uint32_t kAuxBase = 0x40000u;
    // 6-bit 0x32 expands to (0x32 << 2) | (0x32 >> 4) == 0xCB -> 0xFFCBCBCB.
    constexpr std::uint32_t kDayArgb = 0xFFCBCBCBu;

    auto set_dac_all = [](VgaMode13Video& vid, std::uint8_t v6) {
      vid.port_out8(0x03C8u, 0u);
      for (int i = 0; i < 768; ++i) {
        vid.port_out8(0x03C9u, v6);
      }
    };
    auto setup_layout0_dgroup = [&](X86Machine& m, std::uint16_t scene_id) {
      util::write_le16(m.guest_ram() + kDsBase + 0x049Cu + 2u, kAuxSeg);
      util::write_le16(m.guest_ram() + kDsBase + 0x049Cu + 10u, 0x0000u);
      util::write_le16(m.guest_ram() + kDsBase + 0x04F8u + 2u, kAuxSeg);
      util::write_le16(m.guest_ram() + kDsBase + 0x04F8u + 10u, 0x0100u);
      util::write_le16(m.guest_ram() + kDsBase + 0x0CB2u + 2u, kAuxSeg);
      util::write_le16(m.guest_ram() + kDsBase + 0x0CB2u + 10u, 0x0200u);
      util::write_le16(m.guest_ram() + kDsBase + 0x0DB0u, 1u);  // fScreenFadedOut
      util::write_le16(m.guest_ram() + kDsBase + 0x0DC6u, scene_id);
      util::write_le16(m.guest_ram() + kDsBase + 0x0DCAu, 384u);
      util::write_le16(m.guest_ram() + kDsBase + 0x0DE4u, 41u * 32u);
      util::write_le16(m.guest_ram() + kDsBase + 0x0DE6u, 18u * 16u);
      std::fill_n(m.guest_ram() + kAuxBase + 0x0200u, 1536u, 0x08u);
      set_dac_all(m.video(), 0x04u);
    };

    // 3a. Vanilla config (travel = false): anchors PAL ticks, MUST NOT install
    //     INT 0xFB, and MUST leave `cmpw [0x0E4E], 0` (`83 3E 4E 0E 00`) unpatched.
    {
      MachineConfig vcfg;
      vcfg.game_dir = gdir;
      vcfg.save_dir = sdir;
      vcfg.exe_name = "OVERW.COM";
      vcfg.deterministic = true;
      vcfg.cheats.travel = false;
      X86Machine vm(vcfg);
      EXT_TRUE(vm.boot("OVERW.COM"));
      for (int i = 0; i < 3; ++i) {
        vm.run_frame(1.0 / 60.0, 0.005);
      }
      EXT_TRUE(vm.pal_hooks_installed());
      EXT_TRUE(!vm.pal_overworld_hooked());
      const std::uint32_t patch_lin =
          (static_cast<std::uint32_t>(vm.emu()->x86.R_CS) << 4) + 0x0E47u;
      EXT_EQ(vm.guest_ram()[patch_lin + 0u], 0x83u);
      EXT_EQ(vm.guest_ram()[patch_lin + 1u], 0x3Eu);
      EXT_EQ(vm.guest_ram()[patch_lin + 2u], 0x4Eu);
      EXT_EQ(vm.guest_ram()[patch_lin + 3u], 0x0Eu);
      EXT_EQ(vm.guest_ram()[patch_lin + 4u], 0x00u);
    }

    // 3b. One-shot `pal_overworld_scanned_` guard: non-matching EXE scans once
    //     and does NOT rescan conventional RAM on subsequent frames.
    {
      MachineConfig ncfg;
      ncfg.game_dir = gdir;
      ncfg.save_dir = sdir;
      ncfg.exe_name = "NOSIG.COM";
      ncfg.deterministic = true;
      ncfg.cheats.travel = true;
      X86Machine nm(ncfg);
      EXT_TRUE(nm.boot("NOSIG.COM"));
      for (int i = 0; i < 2; ++i) {
        nm.run_frame(1.0 / 60.0, 0.005);
      }
      EXT_TRUE(nm.pal_hooks_installed());
      EXT_TRUE(!nm.pal_overworld_hooked());
      // Inject the 22-byte signature AFTER the initial one-shot scan: must NOT hook.
      const std::uint32_t sig_lin =
          (static_cast<std::uint32_t>(nm.emu()->x86.R_CS) << 4) + 0x0E3Eu;
      static constexpr std::uint8_t kSig0[22] = {
          0xA1u, 0xAEu, 0x0Du, 0x35u, 0x01u, 0x00u, 0xA3u, 0xAEu,
          0x0Du, 0x83u, 0x3Eu, 0x4Eu, 0x0Eu, 0x00u, 0x75u, 0x03u,
          0xE9u, 0x58u, 0xFFu, 0xE9u, 0x50u, 0xFFu,
      };
      std::memcpy(nm.guest_ram() + sig_lin, kSig0, sizeof(kSig0));
      for (int i = 0; i < 2; ++i) {
        nm.run_frame(1.0 / 60.0, 0.005);
      }
      EXT_TRUE(!nm.pal_overworld_hooked());
    }

    // 3c. X86Machine::boot() with `initial_warp` (even with `travel == false`)
    //     and full state reset on reboot (`boot()` called a second time).
    {
      MachineConfig icfg;
      icfg.game_dir = gdir;
      icfg.save_dir = sdir;
      icfg.exe_name = "OVERW.COM";
      icfg.deterministic = true;
      icfg.cheats.travel = false;
      WarpRequest iw{};
      iw.scene_id = 10u;
      iw.tile_x = 22u;
      iw.tile_y = 44u;
      iw.half_h = 1u;
      iw.layer = 1u;
      iw.has_explicit_pos = true;
      iw.run_enter_script = true;
      icfg.cheats.initial_warp = iw;

      X86Machine im(icfg);
      EXT_TRUE(im.boot("OVERW.COM"));
      EXT_TRUE(im.warp_pending());
      EXT_TRUE(im.travel_catalog() != nullptr &&
               im.travel_catalog()->has_sss_data());
      setup_layout0_dgroup(im, 1u);
      for (int i = 0; i < 4; ++i) {
        im.run_frame(1.0 / 60.0, 0.005);
      }
      EXT_TRUE(im.pal_overworld_hooked());
      EXT_TRUE(!im.warp_pending());
      EXT_EQ(im.warp_completed_gen(), 1u);
      EXT_EQ(im.current_scene(), 10u);
      EXT_EQ(im.current_tile_x(), 22u);
      EXT_EQ(im.current_tile_y(), 44u);
      EXT_EQ(util::read_le16(im.guest_ram() + kDsBase + 0x0DE8u), 8u);
      EXT_EQ(util::read_le16(im.guest_ram() + kDsBase + 0x0F02u), 0x000Du);
      EXT_EQ(util::read_le16(im.guest_ram() + kDsBase + 0x0DB0u), 0u);
      EXT_EQ(util::read_le16(im.guest_ram() + kDsBase + 0x0DCAu), 0u);
      EXT_EQ(im.guest_ram()[kAuxBase + 0x0200u], 0x32u);
      EXT_EQ(im.guest_ram()[kAuxBase + 0x0200u + 768u], 0x14u);
      EXT_EQ(im.video().live_palette_argb()[0], kDayArgb);

      // Reboot resets all fast-travel state and re-seeds `initial_warp`.
      EXT_TRUE(im.dos().mcb_free(im.dos().root_psp()));
      EXT_TRUE(im.boot("OVERW.COM"));
      EXT_TRUE(!im.pal_overworld_hooked());
      EXT_TRUE(!im.in_overworld());
      EXT_EQ(im.current_scene(), 0u);
      EXT_EQ(im.current_tile_x(), 0u);
      EXT_EQ(im.current_tile_y(), 0u);
      EXT_EQ(im.warp_completed_gen(), 0u);
      EXT_TRUE(im.warp_pending());
      setup_layout0_dgroup(im, 1u);
      for (int i = 0; i < 4; ++i) {
        im.run_frame(1.0 / 60.0, 0.005);
      }
      EXT_TRUE(im.pal_overworld_hooked());
      EXT_EQ(im.warp_completed_gen(), 1u);
      EXT_EQ(im.current_scene(), 10u);
    }

    // 3d. Synthetic PALS!.EXE (Layout 1: +0x4C DGROUP scalars, +0x50 descriptors,
    //     0x0DFA/0x0E9A overworld signature).
    {
      MachineConfig scfg;
      scfg.game_dir = gdir;
      scfg.save_dir = sdir;
      scfg.exe_name = "OVERWS.COM";
      scfg.deterministic = true;
      scfg.cheats.travel = true;
      X86Machine sm(scfg);
      EXT_TRUE(sm.boot("OVERWS.COM"));

      util::write_le16(sm.guest_ram() + kDsBase + 0x04ECu + 2u, kAuxSeg);
      util::write_le16(sm.guest_ram() + kDsBase + 0x04ECu + 10u, 0x0000u);
      util::write_le16(sm.guest_ram() + kDsBase + 0x0548u + 2u, kAuxSeg);
      util::write_le16(sm.guest_ram() + kDsBase + 0x0548u + 10u, 0x0100u);
      util::write_le16(sm.guest_ram() + kDsBase + 0x0D02u + 2u, kAuxSeg);
      util::write_le16(sm.guest_ram() + kDsBase + 0x0D02u + 10u, 0x0200u);
      util::write_le16(sm.guest_ram() + kDsBase + 0x0DFCu, 1u);  // fScreenFadedOut
      util::write_le16(sm.guest_ram() + kDsBase + 0x0E12u, 1u);  // wNumScene
      util::write_le16(sm.guest_ram() + kDsBase + 0x0E16u, 384u);
      util::write_le16(sm.guest_ram() + kDsBase + 0x0E30u, 41u * 32u);
      util::write_le16(sm.guest_ram() + kDsBase + 0x0E32u, 18u * 16u);
      std::fill_n(sm.guest_ram() + kAuxBase + 0x0200u, 1536u, 0x08u);
      set_dac_all(sm.video(), 0x04u);

      for (int i = 0; i < 3; ++i) {
        sm.run_frame(1.0 / 60.0, 0.005);
      }
      EXT_TRUE(sm.pal_overworld_hooked());
      EXT_TRUE(sm.in_overworld());
      EXT_EQ(sm.current_scene(), 1u);
      EXT_EQ(sm.current_tile_x(), 41u);
      EXT_EQ(sm.current_tile_y(), 18u);

      WarpRequest sw{};
      sw.scene_id = 10u;
      sw.layer = 1u;
      sw.run_enter_script = false;
      EXT_TRUE(sm.request_warp(sw));
      for (int i = 0; i < 4; ++i) {
        sm.run_frame(1.0 / 60.0, 0.005);
      }
      EXT_EQ(sm.warp_completed_gen(), 1u);
      EXT_EQ(sm.current_scene(), 10u);
      EXT_EQ(util::read_le16(sm.guest_ram() + kDsBase + 0x0F02u), 0x0007u);
      EXT_EQ(util::read_le16(sm.guest_ram() + kDsBase + 0x0E34u), 8u);
      EXT_EQ(util::read_le16(sm.guest_ram() + kDsBase + 0x0E26u), 42u);
      EXT_EQ(util::read_le16(sm.guest_ram() + kDsBase + 0x0DFCu), 0u);
      EXT_EQ(util::read_le16(sm.guest_ram() + kDsBase + 0x0E16u), 0u);
      EXT_EQ(sm.guest_ram()[kAuxBase + 0x0200u], 0x32u);
      EXT_EQ(sm.guest_ram()[kAuxBase + 0x0200u + 768u], 0x14u);
      EXT_EQ(sm.video().live_palette_argb()[0], kDayArgb);
      EXT_EQ(util::read_le16(sm.guest_ram() + kAuxBase + 0x0000u + 2u), 160u);
      EXT_EQ(util::read_le16(sm.guest_ram() + kAuxBase + 0x0000u + 4u), 112u);
    }

    // 3e. No-PAT.MKF DAC fallback (`prev_pal_off != 0`) and 768B-only PAT.MKF.
    {
      const auto nopat_dir = td.path / "nopat_game";
      std::filesystem::create_directories(nopat_dir);
      ext_write_bytes(nopat_dir / "SSS.MKF", synth_sss);
      ext_write_bytes(nopat_dir / "OVERW.COM",
                      ext_build_synth_overworld_com(/*pals_layout=*/false));
      MachineConfig ncfg;
      ncfg.game_dir = nopat_dir;
      ncfg.save_dir = sdir;
      ncfg.exe_name = "OVERW.COM";
      ncfg.deterministic = true;
      ncfg.cheats.travel = true;
      X86Machine nm(ncfg);
      EXT_TRUE(nm.boot("OVERW.COM"));
      setup_layout0_dgroup(nm, 1u);
      // Populate guest RAM palette with 0x2A (expands to 0xAA -> 0xFFAAAAAA).
      std::fill_n(nm.guest_ram() + kAuxBase + 0x0200u, 768u, 0x2Au);
      set_dac_all(nm.video(), 0x04u);
      for (int i = 0; i < 3; ++i) {
        nm.run_frame(1.0 / 60.0, 0.005);
      }
      EXT_TRUE(nm.pal_overworld_hooked());
      WarpRequest nw{};
      nw.scene_id = 10u;
      EXT_TRUE(nm.request_warp(nw));
      for (int i = 0; i < 4; ++i) {
        nm.run_frame(1.0 / 60.0, 0.005);
      }
      EXT_EQ(nm.warp_completed_gen(), 1u);
      EXT_EQ(util::read_le16(nm.guest_ram() + kDsBase + 0x0DCAu), 0u);
      EXT_EQ(util::read_le16(nm.guest_ram() + kDsBase + 0x0DB0u), 0u);
      EXT_EQ(nm.video().live_palette_argb()[0], 0xFFAAAAAAu);

      // 768B-only PAT.MKF fallback: copies 768B day without touching byte 768+.
      std::vector<std::uint8_t> day768(768u, 0x24u);
      ext_write_bytes(nopat_dir / "PAT.MKF", ext_make_mkf({day768}));
      EXT_TRUE(nm.dos().mcb_free(nm.dos().root_psp()));
      EXT_TRUE(nm.boot("OVERW.COM"));
      setup_layout0_dgroup(nm, 1u);
      nm.guest_ram()[kAuxBase + 0x0200u + 768u] = 0x5Au;
      for (int i = 0; i < 3; ++i) {
        nm.run_frame(1.0 / 60.0, 0.005);
      }
      EXT_TRUE(nm.request_warp(nw));
      for (int i = 0; i < 4; ++i) {
        nm.run_frame(1.0 / 60.0, 0.005);
      }
      EXT_EQ(nm.guest_ram()[kAuxBase + 0x0200u], 0x24u);
      EXT_EQ(nm.guest_ram()[kAuxBase + 0x0200u + 768u], 0x5Au);
      // 6-bit 0x24 -> (0x24 << 2) | (0x24 >> 4) == 0x92 -> 0xFF929292.
      EXT_EQ(nm.video().live_palette_argb()[0], 0xFF929292u);
    }

    // 3f. Travel-enabled Layout 0 full matrix: Safe Explore, unchanged music
    //     0x0005, Run EnterScript daylight restore, same-scene, reload_flags!=0
    //     deferral, battle deferral + time-based >0.25s expiry, EFLAGS SF/ZF/PF,
    //     MixedAudio::silence_midi(), and synchronized EmuThread pause/unpause
    //     with concurrent pull_stereo_s16 consumer.
    {
      MachineConfig cfg;
      cfg.game_dir = gdir;
      cfg.save_dir = sdir;
      cfg.exe_name = "OVERW.COM";
      cfg.deterministic = true;
      cfg.cheats.travel = true;
      X86Machine m(cfg);
      EXT_TRUE(m.boot("OVERW.COM"));
      setup_layout0_dgroup(m, 1u);

      m.build_travel_catalog();
      for (int i = 0; i < 3; ++i) {
        m.run_frame(1.0 / 60.0, 0.005);
      }
      EXT_TRUE(m.pal_overworld_hooked());
      EXT_TRUE(m.in_overworld());
      EXT_EQ(m.current_scene(), 1u);
      EXT_EQ(m.current_tile_x(), 41u);
      EXT_EQ(m.current_tile_y(), 18u);
      EXT_EQ(util::read_le16(m.guest_ram() + kDsBase + 0x0F00u), 0u);

      // w1: Safe Exploration cross-scene warp (Scene 1 -> Scene 10, music 42,
      //     layer=1): reload_flags=0x0007, wLayer=8, fScreenFadedOut=0, 1536B
      //     PAT[0] restored, VGA DAC updated.
      WarpRequest w1{};
      w1.scene_id = 10u;
      w1.layer = 1u;
      w1.run_enter_script = false;
      EXT_TRUE(m.request_warp(w1));
      EXT_TRUE(m.warp_pending());
      for (int i = 0; i < 4; ++i) {
        m.run_frame(1.0 / 60.0, 0.005);
      }
      EXT_TRUE(!m.warp_pending());
      EXT_EQ(m.warp_completed_gen(), 1u);
      EXT_EQ(m.current_scene(), 10u);
      EXT_EQ(util::read_le16(m.guest_ram() + kDsBase + 0x0F00u), 1u);
      EXT_EQ(util::read_le16(m.guest_ram() + kDsBase + 0x0F02u), 0x0007u);
      EXT_EQ(util::read_le16(m.guest_ram() + kDsBase + 0x0DE8u), 8u);
      EXT_EQ(util::read_le16(m.guest_ram() + kDsBase + 0x0DDAu), 42u);
      EXT_EQ(util::read_le16(m.guest_ram() + kDsBase + 0x0DB0u), 0u);
      EXT_EQ(util::read_le16(m.guest_ram() + kDsBase + 0x0DCAu), 0u);
      EXT_EQ(m.guest_ram()[kAuxBase + 0x0200u], 0x32u);
      EXT_EQ(m.guest_ram()[kAuxBase + 0x0200u + 768u], 0x14u);
      EXT_EQ(m.video().live_palette_argb()[0], kDayArgb);
      EXT_EQ(m.video().live_palette_argb()[255], kDayArgb);
      EXT_EQ(util::read_le16(m.guest_ram() + kAuxBase + 0x0000u + 2u), 160u);
      EXT_EQ(util::read_le16(m.guest_ram() + kAuxBase + 0x0000u + 4u), 112u);
      EXT_EQ(util::read_le16(m.guest_ram() + kAuxBase + 0x0100u + 0u),
             static_cast<std::uint16_t>(25u * 32u + 16u));
      EXT_EQ(util::read_le16(m.guest_ram() + kAuxBase + 0x0100u + 2u),
             static_cast<std::uint16_t>(44u * 16u + 8u));

      // Unchanged-music Safe Exploration cross-scene warp (Scene 10 -> Scene 14
      // with wNumMusic pre-set to 49 == sp14.music_id): reload_flags MUST be 0x0005!
      util::write_le16(m.guest_ram() + kDsBase + 0x0DDAu, 49u);
      WarpRequest w1b{};
      w1b.scene_id = 14u;
      w1b.run_enter_script = false;
      EXT_TRUE(m.request_warp(w1b));
      for (int i = 0; i < 4; ++i) {
        m.run_frame(1.0 / 60.0, 0.005);
      }
      EXT_EQ(m.warp_completed_gen(), 2u);
      EXT_EQ(m.current_scene(), 14u);
      EXT_EQ(util::read_le16(m.guest_ram() + kDsBase + 0x0F02u), 0x0005u);
      EXT_EQ(util::read_le16(m.guest_ram() + kDsBase + 0x0DDAu), 49u);

      // w2: Run EnterScript cross-scene warp (Scene 14 -> Scene 12):
      //     reload_flags=0x000D AND still restores daylight 1536B PAT[0], DAC,
      //     wPaletteOffset=0, and fScreenFadedOut=0!
      util::write_le16(m.guest_ram() + kDsBase + 0x0DB0u, 1u);
      util::write_le16(m.guest_ram() + kDsBase + 0x0DCAu, 384u);
      std::fill_n(m.guest_ram() + kAuxBase + 0x0200u, 1536u, 0x05u);
      set_dac_all(m.video(), 0x02u);
      WarpRequest w2{};
      w2.scene_id = 12u;
      w2.run_enter_script = true;
      EXT_TRUE(m.request_warp(w2));
      for (int i = 0; i < 4; ++i) {
        m.run_frame(1.0 / 60.0, 0.005);
      }
      EXT_EQ(m.warp_completed_gen(), 3u);
      EXT_EQ(m.current_scene(), 12u);
      EXT_EQ(util::read_le16(m.guest_ram() + kDsBase + 0x0F02u), 0x000Du);
      EXT_EQ(util::read_le16(m.guest_ram() + kDsBase + 0x0DB0u), 0u);
      EXT_EQ(util::read_le16(m.guest_ram() + kDsBase + 0x0DCAu), 0u);
      EXT_EQ(m.guest_ram()[kAuxBase + 0x0200u], 0x32u);
      EXT_EQ(m.guest_ram()[kAuxBase + 0x0200u + 768u], 0x14u);
      EXT_EQ(m.video().live_palette_argb()[0], kDayArgb);

      // w3: Same-scene warp (Scene 12 -> Scene 12) MUST omit Bit 2 (0x04) and
      //     update current_tile_x/y to (30, 60)!
      WarpRequest w3{};
      w3.scene_id = 12u;
      w3.has_explicit_pos = true;
      w3.tile_x = 30u;
      w3.tile_y = 60u;
      w3.run_enter_script = false;
      EXT_TRUE(m.request_warp(w3));
      for (int i = 0; i < 4; ++i) {
        m.run_frame(1.0 / 60.0, 0.005);
      }
      EXT_EQ(m.warp_completed_gen(), 4u);
      EXT_EQ(m.current_tile_x(), 30u);
      EXT_EQ(m.current_tile_y(), 60u);
      EXT_EQ(util::read_le16(m.guest_ram() + kDsBase + 0x0F02u), 0x0001u);

      WarpRequest w4 = w3;
      w4.run_enter_script = true;
      EXT_TRUE(m.request_warp(w4));
      for (int i = 0; i < 4; ++i) {
        m.run_frame(1.0 / 60.0, 0.005);
      }
      EXT_EQ(m.warp_completed_gen(), 5u);
      EXT_EQ(util::read_le16(m.guest_ram() + kDsBase + 0x0F02u), 0x0009u);

      // reload_flags != 0 deferral: when DS:[0x0E4E] != 0, INT 0xFB MUST NOT
      // consume pending_warp_ until the in-flight reload completes.
      util::write_le16(m.guest_ram() + kDsBase + 0x0DC8u, 12u);
      util::write_le16(m.guest_ram() + kDsBase + 0x0E4Eu, 0x0004u);
      WarpRequest w_def{};
      w_def.scene_id = 14u;
      EXT_TRUE(m.request_warp(w_def));
      m.emu()->x86.R_EIP = 0x0E47u;
      m.step_instructions(1u);  // Executes INT 0xFB with wReloadFlags == 0x0004
      EXT_TRUE(m.warp_pending());
      EXT_EQ(m.warp_completed_gen(), 5u);
      EXT_EQ(util::read_le16(m.guest_ram() + kDsBase + 0x0E4Eu), 0x0004u);
      EXT_EQ(m.emu()->x86.R_EFLG & FB_ZF, 0u);
      // Now let the mock reload stub clear 0x0E4E and execute the next overworld pass.
      for (int i = 0; i < 4; ++i) {
        m.run_frame(1.0 / 60.0, 0.005);
      }
      EXT_TRUE(!m.warp_pending());
      EXT_EQ(m.warp_completed_gen(), 6u);
      EXT_EQ(m.current_scene(), 14u);

      // EFLAGS emulation: verify SF=1 (0x8000), odd parity (0x0001), ZF=1 (0x0000),
      // and clearing of dirty CF/OF/AF/ZF/SF/PF bits across INT 0xFB.
      {
        const std::uint32_t saved_eip = m.emu()->x86.R_EIP;
        const unsigned kArithFlags =
            FB_CF | FB_OF | FB_AF | FB_ZF | FB_SF | FB_PF;

        util::write_le16(m.guest_ram() + kDsBase + 0x0E4Eu, 0x8000u);
        m.emu()->x86.R_EFLG =
            (m.emu()->x86.R_EFLG & ~kArithFlags) | FB_CF | FB_OF | FB_AF | FB_ZF;
        m.emu()->x86.R_EIP = 0x0E47u;
        m.step_instructions(1u);
        EXT_EQ(m.emu()->x86.R_EFLG & (FB_CF | FB_OF | FB_AF | FB_ZF), 0u);
        EXT_TRUE((m.emu()->x86.R_EFLG & FB_SF) != 0u);
        EXT_TRUE((m.emu()->x86.R_EFLG & FB_PF) != 0u);

        util::write_le16(m.guest_ram() + kDsBase + 0x0E4Eu, 0x0001u);
        m.emu()->x86.R_EFLG |= kArithFlags;
        m.emu()->x86.R_EIP = 0x0E47u;
        m.step_instructions(1u);
        EXT_EQ(m.emu()->x86.R_EFLG & kArithFlags, 0u);

        util::write_le16(m.guest_ram() + kDsBase + 0x0E4Eu, 0x0000u);
        m.emu()->x86.R_EFLG =
            (m.emu()->x86.R_EFLG & ~kArithFlags) | FB_CF | FB_OF | FB_AF | FB_SF;
        m.emu()->x86.R_EIP = 0x0E47u;
        m.step_instructions(1u);
        EXT_EQ(m.emu()->x86.R_EFLG & (FB_CF | FB_OF | FB_AF | FB_SF), 0u);
        EXT_TRUE((m.emu()->x86.R_EFLG & FB_ZF) != 0u);
        EXT_TRUE((m.emu()->x86.R_EFLG & FB_PF) != 0u);

        m.emu()->x86.R_EIP = saved_eip;
      }

      // Battle deferral + time-based `in_overworld()` (>0.25s expiry):
      // While DS:[0x0E4C] != 0, warp stays queued AND `overworld_age_sec_` advances
      // purely by simulated dt_sec (NOT a fixed frame count).
      util::write_le16(m.guest_ram() + kDsBase + 0x0E4Cu, 1u);
      WarpRequest w5{};
      w5.scene_id = 10u;
      EXT_TRUE(m.request_warp(w5));
      for (int i = 0; i < 10; ++i) {
        m.run_frame(0.005, 0.005);  // 10 * 5ms = 0.05s <= 0.25s
      }
      EXT_TRUE(m.in_overworld());
      EXT_TRUE(m.warp_pending());
      EXT_EQ(m.warp_completed_gen(), 6u);
      for (int i = 0; i < 5; ++i) {
        m.run_frame(0.050, 0.005);  // +0.25s -> 0.30s > 0.25s
      }
      EXT_TRUE(!m.in_overworld());
      EXT_TRUE(m.warp_pending());
      // Clear battle flag -> overworld resumes and queued warp executes!
      util::write_le16(m.guest_ram() + kDsBase + 0x0E4Cu, 0u);
      for (int i = 0; i < 4; ++i) {
        m.run_frame(1.0 / 60.0, 0.005);
      }
      EXT_TRUE(m.in_overworld());
      EXT_TRUE(!m.warp_pending());
      EXT_EQ(m.warp_completed_gen(), 7u);
      EXT_EQ(m.current_scene(), 10u);

      // Reject invalid WarpRequest fields cleanly (valid() & unplayable scene).
      {
        WarpRequest ok_layer{};
        ok_layer.scene_id = 10u;
        ok_layer.layer = 1u;
        EXT_TRUE(ok_layer.valid());

        WarpRequest bad_req{};
        EXT_TRUE(!m.request_warp(bad_req));
        bad_req.scene_id = 20u;  // map_id == 0 in synthetic SSS.MKF
        EXT_TRUE(!m.request_warp(bad_req));

        WarpRequest bad_layer{};
        bad_layer.scene_id = 10u;
        bad_layer.layer = 2u;
        EXT_TRUE(!bad_layer.valid() && !m.request_warp(bad_layer));

        WarpRequest bad_tx{};
        bad_tx.scene_id = 10u;
        bad_tx.tile_x = 64u;
        EXT_TRUE(!bad_tx.valid() && !m.request_warp(bad_tx));

        WarpRequest bad_ty{};
        bad_ty.scene_id = 10u;
        bad_ty.tile_y = 128u;
        EXT_TRUE(!bad_ty.valid() && !m.request_warp(bad_ty));

        WarpRequest bad_h{};
        bad_h.scene_id = 10u;
        bad_h.half_h = 2u;
        EXT_TRUE(!bad_h.valid() && !m.request_warp(bad_h));
      }

      // MixedAudio::silence_midi() with atomic recording MidiEventSink,
      // unpause prefill_silence(2048u) (!drain_audio_ vs drain_audio_), and
      // synchronized EmuThread pause/unpause with concurrent pull_stereo_s16 consumer.
      struct AtomicMidiSink final : public MidiEventSink {
        std::atomic<int> all_offs{0};
        std::atomic<int> gm_resets{0};
        void note_on(std::uint8_t, std::uint8_t, std::uint8_t) override {}
        void note_off(std::uint8_t, std::uint8_t, std::uint8_t) override {}
        void poly_pressure(std::uint8_t, std::uint8_t, std::uint8_t) override {}
        void control_change(std::uint8_t, std::uint8_t, std::uint8_t) override {}
        void program_change(std::uint8_t, std::uint8_t) override {}
        void channel_pressure(std::uint8_t, std::uint8_t) override {}
        void pitch_bend(std::uint8_t, std::uint16_t) override {}
        void gm_reset() override {
          gm_resets.fetch_add(1, std::memory_order_relaxed);
        }
        void all_sound_off() override {
          all_offs.fetch_add(1, std::memory_order_release);
        }
        void set_volume_percent(int) noexcept override {}
        void set_realtime_output_enabled(bool) noexcept override {}
        bool renders_to_mixer() const noexcept override { return false; }
        void render_stereo_f32(float*, std::uint32_t) override {}
        std::string_view backend_name() const noexcept override { return "AtomRec"; }
      };
      auto midi_sink = std::make_shared<AtomicMidiSink>();
      m.audio().attach_midi_synth(midi_sink);
      m.audio().set_output_enabled(true);
      m.audio().drain_consumer();

      PixelUpscaler up(4);
      EmuSession sess(m, up);
      EXT_TRUE(!sess.paused());
      sess.apply(HostCmd::set_paused(true));
      EXT_TRUE(sess.paused());
      EXT_EQ(midi_sink->all_offs.load(std::memory_order_acquire), 1);
      EXT_EQ(midi_sink->gm_resets.load(std::memory_order_relaxed), 0);
      // Duplicate SetPaused(true) is a no-op (does not re-fire all_sound_off).
      sess.apply(HostCmd::set_paused(true));
      EXT_EQ(midi_sink->all_offs.load(std::memory_order_acquire), 1);

      // Unpause with drain_audio_ == false schedules 2048 silent prefill frames.
      sess.apply(HostCmd::set_paused(false));
      EXT_TRUE(!sess.paused());
      m.audio().advance_seconds(1.0 / 60.0);
      EXT_TRUE(m.audio().buffered_frames() >= 2048u);
      {
        std::vector<std::int16_t> pre_buf(2048u * 2u, 123);
        const std::uint32_t got =
            m.audio().pull_stereo_s16(pre_buf.data(), 2048u);
        EXT_EQ(got, 2048u);
        bool all_zero = true;
        for (std::int16_t s : pre_buf) {
          if (s != 0) all_zero = false;
        }
        EXT_TRUE(all_zero);
      }
      m.audio().drain_consumer();

      // Unpause with drain_audio_ == true does NOT prefill silence.
      sess.apply(HostCmd::set_drain_audio(true));
      sess.apply(HostCmd::set_paused(true));
      EXT_EQ(midi_sink->all_offs.load(std::memory_order_acquire), 2);
      sess.apply(HostCmd::set_paused(false));
      m.audio().advance_seconds(1.0 / 60.0);
      EXT_EQ(m.audio().buffered_frames(), 0u);
      sess.apply(HostCmd::set_drain_audio(false));
      m.audio().set_output_enabled(true);
      m.audio().drain_consumer();

      // Synchronized EmuThread pause/unpause with concurrent pull_stereo_s16 consumer.
      FrameMailbox mb;
      HostCommandQueue cq;
      EmuThread th;
      std::atomic<bool> stop_consumer{false};
      std::atomic<std::uint64_t> consumer_frames{0u};
      std::thread consumer([&]() {
        std::array<std::int16_t, 256 * 2> pcm{};
        while (!stop_consumer.load(std::memory_order_acquire)) {
          const std::uint32_t n = m.audio().pull_stereo_s16(pcm.data(), 256u);
          if (n > 0u) {
            consumer_frames.fetch_add(n, std::memory_order_relaxed);
          } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          }
        }
      });

      th.start(sess, mb, cq, EmuSession::LoopOptions{0.005, false, false});
      const auto t_deadline =
          std::chrono::steady_clock::now() + std::chrono::seconds(3);
      while (mb.acquire() == nullptr &&
             std::chrono::steady_clock::now() < t_deadline) {
        mb.wait_for_fresh_until(std::chrono::steady_clock::now() +
                                std::chrono::milliseconds(20));
      }
      EXT_TRUE(mb.current_acquired() != nullptr);

      // Pause EmuThread and synchronize via atomic `all_offs` + mailbox quiescence.
      const int offs_before_pause =
          midi_sink->all_offs.load(std::memory_order_acquire);
      cq.push(HostCmd::set_paused(true));
      while (midi_sink->all_offs.load(std::memory_order_acquire) ==
                 offs_before_pause &&
             std::chrono::steady_clock::now() < t_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
      EXT_EQ(midi_sink->all_offs.load(std::memory_order_acquire),
             offs_before_pause + 1);
      // Drain any frame published right before SetPaused took effect, then
      // confirm mailbox remains quiescent while EmuThread sleeps in `if (paused_)`.
      while (mb.acquire() != nullptr) {
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
      EXT_TRUE(mb.acquire() == nullptr);

      // Queue w6 while paused: must NOT complete until unpaused!
      const std::uint32_t gen_before =
          mb.current_acquired()->status.warp_completed_gen;
      WarpRequest w6{};
      w6.scene_id = 18u;
      cq.push(HostCmd::request_warp(w6));
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      EXT_TRUE(mb.acquire() == nullptr);

      // Unpause -> wait deterministically for w6 completion in published status!
      cq.push(HostCmd::set_paused(false));
      bool w6_done = false;
      while (!w6_done && std::chrono::steady_clock::now() < t_deadline) {
        if (const auto* sl = mb.acquire()) {
          if (sl->status.warp_completed_gen > gen_before &&
              sl->status.current_scene == 18u) {
            w6_done = true;
            break;
          }
        }
        mb.wait_for_fresh_until(std::chrono::steady_clock::now() +
                                std::chrono::milliseconds(20));
      }
      stop_consumer.store(true, std::memory_order_release);
      consumer.join();
      th.stop();
      EXT_TRUE(w6_done);
      EXT_TRUE(!sess.paused());
      EXT_EQ(m.current_scene(), 18u);
      EXT_EQ(midi_sink->gm_resets.load(std::memory_order_relaxed), 0);
      EXT_TRUE(consumer_frames.load(std::memory_order_relaxed) > 0u);
    }
  }

  // 4. GlRenderer overlay upload, GL_TEXTURE1 non-overlay RGBA8 binding,
  //    u_overlay_active modes 0/1/2, GenTextures/TexImage2D/TexSubImage2D
  //    error handling, resize reallocation, and zero GL object leaks.
  {
    ExtMockGlState st{};
    g_emg = &st;
    gpu::GlProcs procs{};
    EXT_TRUE(procs.load(&ext_mock_gl_proc));

    // Uninitialized renderer guards.
    gpu::GlRenderer glr;
    std::vector<std::uint32_t> ov_px(640u * 400u, 0xD0112233u);
    EXT_TRUE(!glr.upload_overlay(ov_px.data(), 640, 400));
    glr.present(1280, 960, 0, 0, 1280, 960);
    EXT_EQ(st.draw_calls, 0);

    EXT_TRUE(glr.init(procs));
    EXT_TRUE(!glr.upload_overlay(nullptr, 640, 400));
    EXT_TRUE(!glr.upload_overlay(ov_px.data(), 0, 400));
    EXT_TRUE(!glr.upload_overlay(ov_px.data(), 99999, 400));

    // GenTextures returning 0 resets overlay_visible_ to false.
    glr.set_overlay_visible(true);
    st.fail_gen_tex = 1;
    EXT_TRUE(!glr.upload_overlay(ov_px.data(), 640, 400));
    EXT_TRUE(!glr.overlay_visible());
    st.fail_gen_tex = 0;

    // TexImage2D failure on first allocation cleans up tex_overlay_ & resets visible.
    glr.set_overlay_visible(true);
    st.fail_tex_err = 0x0505u;
    EXT_TRUE(!glr.upload_overlay(ov_px.data(), 640, 400));
    EXT_TRUE(!glr.overlay_visible());
    st.fail_tex_err = 0u;

    // Valid allocation -> TexSubImage2D reuse -> TexSubImage2D error preserves
    // tex_overlay_ (subsequent valid upload still uses TexSubImage2D).
    const int img_before_alloc = st.tex_image_calls;
    EXT_TRUE(glr.upload_overlay(ov_px.data(), 640, 400));
    EXT_EQ(st.tex_image_calls, img_before_alloc + 1);
    const std::size_t live_after_ov = st.live_objects.size();

    const int sub_before = st.tex_sub_calls;
    EXT_TRUE(glr.upload_overlay(ov_px.data(), 640, 400));
    EXT_EQ(st.tex_sub_calls, sub_before + 1);
    EXT_EQ(st.tex_image_calls, img_before_alloc + 1);

    st.fail_tex_sub_err = 0x0505u;
    EXT_TRUE(!glr.upload_overlay(ov_px.data(), 640, 400));
    st.fail_tex_sub_err = 0u;
    EXT_EQ(st.live_objects.size(), live_after_ov);
    EXT_TRUE(glr.upload_overlay(ov_px.data(), 640, 400));
    EXT_EQ(st.tex_image_calls, img_before_alloc + 1);

    // Resize reallocation (`overlay_w_ != w`): reallocates via TexImage2D in place.
    std::vector<std::uint32_t> small_ov(320u * 200u, 0xD0223344u);
    EXT_TRUE(glr.upload_overlay(small_ov.data(), 320, 200));
    EXT_EQ(st.tex_image_calls, img_before_alloc + 2);
    EXT_EQ(st.live_objects.size(), live_after_ov);
    EXT_TRUE(glr.upload_overlay(ov_px.data(), 640, 400));
    EXT_EQ(st.tex_image_calls, img_before_alloc + 3);
    EXT_EQ(st.live_objects.size(), live_after_ov);

    // Early-F8 present before any composed game frame (`u_overlay_active == 2`).
    glr.set_overlay_visible(true);
    EXT_TRUE(glr.overlay_visible());
    int draws_before = st.draw_calls;
    glr.present(1280, 960, 0, 0, 1280, 960);
    EXT_EQ(st.draw_calls, draws_before + 1);
    EXT_EQ(st.last_draw_overlay_active, 2);
    EXT_TRUE(st.last_draw_tex0 != 0u && st.last_draw_tex0 == st.last_draw_tex1);
    EXT_EQ(st.tex_internal_fmt[st.last_draw_tex1],
           static_cast<gpu::GLint>(gpu::kGlRgba8));
    EXT_EQ(st.last_draw_active_unit, gpu::kGlTexture0);

    // Compose a game frame (Pass 1 binds integer tex_palette_ to GL_TEXTURE1!).
    GpuFrameMailbox::Slot slot{};
    slot.gen = 1u;
    slot.src_w = 320;
    slot.src_h = 200;
    slot.out_w = 640;
    slot.out_h = 400;
    slot.scale = 2;
    slot.mode = UpscaleMode::Sharp2x;
    slot.full_recompose_gen = 1u;
    slot.vram.fill(1u);
    slot.vram_tile_gen.fill(1u);
    slot.compose_tile_gen.fill(1u);
    EXT_TRUE(glr.upload_and_compose(slot).ok);

    // Present with overlay ON (`u_overlay_active == 1`, GL_TEXTURE1 == tex_overlay_ RGBA8).
    draws_before = st.draw_calls;
    glr.present(1280, 960, 0, 0, 1280, 960);
    EXT_EQ(st.draw_calls, draws_before + 1);
    EXT_EQ(st.last_draw_overlay_active, 1);
    EXT_TRUE(st.last_draw_tex0 != 0u && st.last_draw_tex1 != 0u &&
             st.last_draw_tex0 != st.last_draw_tex1);
    EXT_EQ(st.tex_internal_fmt[st.last_draw_tex0],
           static_cast<gpu::GLint>(gpu::kGlRgba8));
    EXT_EQ(st.tex_internal_fmt[st.last_draw_tex1],
           static_cast<gpu::GLint>(gpu::kGlRgba8));
    EXT_EQ(st.last_draw_active_unit, gpu::kGlTexture0);

    // Present with overlay OFF (`u_overlay_active == 0`, GL_TEXTURE1 MUST bind
    // tex_composed_ RGBA8, NEVER Pass 1's integer tex_palette_!).
    glr.set_overlay_visible(false);
    draws_before = st.draw_calls;
    glr.present(1280, 960, 0, 0, 1280, 960);
    EXT_EQ(st.draw_calls, draws_before + 1);
    EXT_EQ(st.last_draw_overlay_active, 0);
    EXT_TRUE(st.last_draw_tex0 != 0u && st.last_draw_tex1 == st.last_draw_tex0);
    EXT_EQ(st.tex_internal_fmt[st.last_draw_tex1],
           static_cast<gpu::GLint>(gpu::kGlRgba8));
    EXT_EQ(st.last_draw_active_unit, gpu::kGlTexture0);

    glr.shutdown();
    EXT_TRUE(st.live_objects.empty());
    g_emg = nullptr;
  }
}

}  // namespace

void run_extended_coverage_tests(int& passed, int& failures) {
  g_ext_passed = &passed;
  g_ext_failures = &failures;
  test_dos_kernel_comprehensive();
  test_ems_comprehensive();
  test_machine_audio_video_xms_comprehensive();
  test_vfs_manifest_cheats_gpu_upscaler_cli();
  test_idle_yielding_and_smooth_fade();
  test_general_midi_and_mpu401();
  test_branching_endings();
  test_audio_xms_dma_and_timing();
  test_fast_travel();
  pal::SdlHostTestPeer::run_all();
}
