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
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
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
#include "present_tracker.h"
#include "render_policy.h"
#include "runtime_cli.h"
#include "sdl_host.h"
#include "upscaler.h"
#include "util/function_ref.h"
#include "util/png_io.h"
#include "util/simd_blend.h"
#include "util/string_util.h"
#include "util/thread_pool.h"
#include "util/win32_platform.h"
#include "video.h"

namespace {

std::atomic<int> g_failures{0};
std::atomic<int> g_passed{0};
std::mutex g_log_mu;

#define EXPECT_TRUE(cond)                                                     \
  do {                                                                        \
    if (!(cond)) {                                                            \
      std::lock_guard<std::mutex> _lg(g_log_mu);                              \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_TRUE(" \
                << #cond << ")\n";                                            \
      g_failures.fetch_add(1, std::memory_order_relaxed);                     \
    } else {                                                                  \
      g_passed.fetch_add(1, std::memory_order_relaxed);                       \
    }                                                                         \
  } while (0)

template <typename T>
void print_val(std::ostream& os, const T& v) {
  if constexpr (std::is_enum_v<T>) {
    os << static_cast<std::underlying_type_t<T>>(v);
  } else {
    os << v;
  }
}

#define EXPECT_EQ(a, b)                                                       \
  do {                                                                        \
    const auto _va = (a);                                                     \
    const auto _vb = (b);                                                     \
    if (!(_va == _vb)) {                                                      \
      std::lock_guard<std::mutex> _lg(g_log_mu);                              \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_EQ("  \
                << #a << ", " << #b << ") got ";                              \
      print_val(std::cerr, _va);                                              \
      std::cerr << " vs ";                                                    \
      print_val(std::cerr, _vb);                                              \
      std::cerr << "\n";                                                      \
      g_failures.fetch_add(1, std::memory_order_relaxed);                     \
    } else {                                                                  \
      g_passed.fetch_add(1, std::memory_order_relaxed);                       \
    }                                                                         \
  } while (0)

unsigned long current_test_pid() noexcept {
#ifdef _WIN32
  return static_cast<unsigned long>(_getpid());
#else
  return static_cast<unsigned long>(getpid());
#endif
}

struct ScopedEnvVar {
  std::string name;
  bool had_prev = false;
  std::string prev;

  ScopedEnvVar(std::string var_name, const char* new_val)
      : name(std::move(var_name)) {
    if (const char* cur = std::getenv(name.c_str()); cur != nullptr) {
      had_prev = true;
      prev = cur;
    }
    set(new_val);
  }
  ~ScopedEnvVar() { set(had_prev ? prev.c_str() : nullptr); }

  void set(const char* val) const {
#ifdef _WIN32
    _putenv_s(name.c_str(), val ? val : "");
#else
    if (val != nullptr) {
      setenv(name.c_str(), val, 1);
    } else {
      unsetenv(name.c_str());
    }
#endif
  }
};

struct TempDir {
  std::filesystem::path path;
  explicit TempDir(const char* prefix) {
    static std::atomic<int> counter{0};
    const auto tmp_root = std::filesystem::temp_directory_path();
    const unsigned long pid = current_test_pid();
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
    throw std::runtime_error("Failed to create unique TempDir");
  }
  ~TempDir() {
    if (!path.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
  }
};

void write_bytes(const std::filesystem::path& p,
                 const std::vector<std::uint8_t>& data) {
  std::filesystem::create_directories(p.parent_path());
  std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
  if (!data.empty()) {
    ofs.write(reinterpret_cast<const char*>(data.data()),
              static_cast<std::streamsize>(data.size()));
  }
  ofs.flush();
  EXPECT_TRUE(ofs.good());
}

void write_le16(std::uint8_t* p, std::uint16_t v) {
  p[0] = static_cast<std::uint8_t>(v & 0xFFu);
  p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
}

std::uint16_t read_le16(const std::uint8_t* p) {
  return static_cast<std::uint16_t>(p[0]) |
         (static_cast<std::uint16_t>(p[1]) << 8);
}

void write_le32(std::uint8_t* p, std::uint32_t v) {
  write_le16(p, static_cast<std::uint16_t>(v & 0xFFFFu));
  write_le16(p + 2, static_cast<std::uint16_t>((v >> 16) & 0xFFFFu));
}

std::uint32_t read_le32(const std::uint8_t* p) {
  return static_cast<std::uint32_t>(read_le16(p)) |
         (static_cast<std::uint32_t>(read_le16(p + 2)) << 16);
}

// ============================================================================
// 1. Utility modules: string_util, png_io, thread_pool, simd_blend, win32
// ============================================================================
void test_utilities() {
  using namespace pal;

  // string_util
  EXPECT_EQ(util::ascii_upper("Pal!.Exe"), "PAL!.EXE");
  EXPECT_EQ(util::ascii_lower("XBR4X"), "xbr4x");
  EXPECT_TRUE(util::is_ascii_digit('7'));
  EXPECT_TRUE(!util::is_ascii_digit('x'));
  EXPECT_TRUE(util::is_ascii_hex_digit('a'));
  EXPECT_TRUE(util::is_ascii_hex_digit('F'));
  EXPECT_TRUE(!util::is_ascii_hex_digit('g'));

  int iv = 0;
  EXPECT_TRUE(util::parse_int_strict("42", 0, 100, iv));
  EXPECT_EQ(iv, 42);
  EXPECT_TRUE(util::parse_int_strict("-5", -10, 10, iv));
  EXPECT_EQ(iv, -5);
  EXPECT_TRUE(!util::parse_int_strict("", 0, 10, iv));
  EXPECT_TRUE(!util::parse_int_strict("-", -10, 10, iv));
  EXPECT_TRUE(!util::parse_int_strict("12a", 0, 100, iv));
  EXPECT_TRUE(!util::parse_int_strict("101", 0, 100, iv));
  EXPECT_TRUE(!util::parse_int_strict("1", 10, 5, iv));
  EXPECT_TRUE(util::parse_int_strict(
      "2147483647", std::numeric_limits<int>::min(),
      std::numeric_limits<int>::max(), iv));
  EXPECT_EQ(iv, std::numeric_limits<int>::max());
  EXPECT_TRUE(util::parse_int_strict(
      "-2147483648", std::numeric_limits<int>::min(),
      std::numeric_limits<int>::max(), iv));
  EXPECT_EQ(iv, std::numeric_limits<int>::min());
  EXPECT_TRUE(!util::parse_int_strict(
      "2147483648", std::numeric_limits<int>::min(),
      std::numeric_limits<int>::max(), iv));
  EXPECT_TRUE(!util::parse_int_strict(
      "-2147483649", std::numeric_limits<int>::min(),
      std::numeric_limits<int>::max(), iv));

  std::uint64_t hv = 0;
  EXPECT_TRUE(util::parse_u64_hex_strict("1a2B3c", hv));
  EXPECT_EQ(hv, 0x1A2B3Cu);
  EXPECT_TRUE(util::parse_u64_hex_strict("FFFFFFFFFFFFFFFF", hv));
  EXPECT_EQ(hv, std::numeric_limits<std::uint64_t>::max());
  EXPECT_TRUE(!util::parse_u64_hex_strict("10000000000000000", hv));
  EXPECT_TRUE(!util::parse_u64_hex_strict("", hv));
  EXPECT_TRUE(!util::parse_u64_hex_strict("zz", hv));

  // FunctionRef<void(...)> bound to non-void-returning callable
  int fn_acc = 0;
  auto non_void_cb = [&](int v) -> int {
    fn_acc += v;
    return fn_acc;
  };
  FunctionRef<void(int)> vref(non_void_cb);
  vref(7);
  EXPECT_EQ(fn_acc, 7);

  EXPECT_TRUE(util::is_win32_reserved_device_stem("CON.txt"));
  EXPECT_TRUE(util::is_win32_reserved_device_stem("nul "));
  EXPECT_TRUE(util::is_win32_reserved_device_stem("COM1.DAT"));
  EXPECT_TRUE(util::is_win32_reserved_device_stem("lpt9"));
  EXPECT_TRUE(!util::is_win32_reserved_device_stem("PAL.EXE"));
  EXPECT_TRUE(!util::is_win32_reserved_device_stem("COM0"));

  const auto p = util::utf8_to_path("abc/def.txt");
  EXPECT_EQ(util::path_to_utf8(p), "abc/def.txt");
  EXPECT_TRUE(util::utf8_to_path("").empty());
  const std::string cjk_rel = "\xE4\xBB\x99\xE5\x8A\x8D/\xE5\xAD\x98\xE6\xAA\x94_1.png";
  EXPECT_EQ(util::path_to_utf8(util::utf8_to_path(cjk_rel)), cjk_rel);

  // png_io round-trip, CJK UTF-8 path, and libpng longjmp / corrupt input recovery
  TempDir td("pal_util");
  const int w = 17, h = 13;
  std::vector<std::uint32_t> img(static_cast<std::size_t>(w * h));
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      const std::uint8_t a = static_cast<std::uint8_t>((x * 15 + y * 7) & 0xFF);
      const std::uint8_t r = static_cast<std::uint8_t>((x * 11) & 0xFF);
      const std::uint8_t g = static_cast<std::uint8_t>((y * 19) & 0xFF);
      const std::uint8_t b = static_cast<std::uint8_t>(((x + y) * 9) & 0xFF);
      img[static_cast<std::size_t>(y * w + x)] =
          (static_cast<std::uint32_t>(a) << 24) |
          (static_cast<std::uint32_t>(r) << 16) |
          (static_cast<std::uint32_t>(g) << 8) | b;
    }
  }
  const auto png_path = td.path / "roundtrip.png";
  EXPECT_TRUE(png_io::save_argb_png(png_path, w, h, img.data()));
  int rw = 0, rh = 0;
  std::vector<std::uint32_t> loaded;
  EXPECT_TRUE(png_io::load_argb_png(png_path, rw, rh, loaded));
  EXPECT_EQ(rw, w);
  EXPECT_EQ(rh, h);
  EXPECT_TRUE(loaded == img);
  // CJK UTF-8 path round-trip for png_io + FrameProfiler
  const auto cjk_dir = td.path / util::utf8_to_path("\xE4\xBB\x99\xE5\x8A\x8D");
  std::filesystem::create_directories(cjk_dir);
  const auto cjk_png = cjk_dir / util::utf8_to_path("\xE6\x88\xAA\xE5\x9C\x96.png");
  EXPECT_TRUE(png_io::save_argb_png(cjk_png, w, h, img.data()));
  EXPECT_TRUE(png_io::load_argb_png(cjk_png, rw, rh, loaded));
  EXPECT_TRUE(loaded == img);
  {
    FrameProfiler cjk_prof;
    EXPECT_TRUE(cjk_prof.open(cjk_dir / util::utf8_to_path("\xE7\xB4\x80\xE9\x8C\x84.tsv")));
    cjk_prof.write(FrameProfileRow{.frame = 1});
    cjk_prof.flush();
  }
  EXPECT_TRUE(!png_io::save_argb_png(png_path, 0, h, img.data()));
  EXPECT_TRUE(!png_io::save_argb_png(png_path, w, h, nullptr));
  const auto png_blocker = td.path / "png_parent_blocker";
  write_bytes(png_blocker, {'x'});
  EXPECT_TRUE(!png_io::save_argb_png(png_blocker / "out.png", w, h, img.data()));
  EXPECT_TRUE(!png_io::load_argb_png(td.path / "missing.png", rw, rh, loaded));
  write_bytes(td.path / "bad.png", {1, 2, 3, 4, 5, 6, 7, 8});
  EXPECT_TRUE(!png_io::load_argb_png(td.path / "bad.png", rw, rh, loaded));
  // Valid PNG signature + truncated IHDR -> exercises libpng setjmp/longjmp in read_png_header
  write_bytes(td.path / "trunc_ihdr.png",
              {0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au,
               0x00u, 0x00u, 0x00u, 0x0Du, 'I', 'H', 'D', 'R', 0x00u, 0x00u});
  EXPECT_TRUE(!png_io::load_argb_png(td.path / "trunc_ihdr.png", rw, rh, loaded));
  // Truncated/corrupted IDAT from a real PNG -> exercises libpng longjmp in read_png_pixels
  {
    std::ifstream ifs(png_path, std::ios::binary);
    std::vector<std::uint8_t> raw((std::istreambuf_iterator<char>(ifs)),
                                  std::istreambuf_iterator<char>());
    EXPECT_TRUE(raw.size() > 48u);
    std::vector<std::uint8_t> trunc_idat(raw.begin(), raw.begin() + 45);
    write_bytes(td.path / "trunc_idat.png", trunc_idat);
    EXPECT_TRUE(!png_io::load_argb_png(td.path / "trunc_idat.png", rw, rh, loaded));
    std::vector<std::uint8_t> corrupt_idat = raw;
    corrupt_idat[raw.size() - 20u] ^= 0xFFu;
    write_bytes(td.path / "corrupt_idat.png", corrupt_idat);
    EXPECT_TRUE(!png_io::load_argb_png(td.path / "corrupt_idat.png", rw, rh, loaded));
  }
  // Oversized PNG dimensions (> 8192) with valid IHDR CRC -> rejected before pixel alloc
  {
    std::vector<std::uint8_t> big_png = {
        0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au,
        0x00u, 0x00u, 0x00u, 0x0Du,
        'I', 'H', 'D', 'R',
        0x00u, 0x00u, 0x27u, 0x10u,  // width = 10000 (> 8192)
        0x00u, 0x00u, 0x00u, 0x01u,  // height = 1
        0x08u, 0x06u, 0x00u, 0x00u, 0x00u,
    };
    // Compute IEEE CRC-32 over IHDR type + data
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 12u; i < big_png.size(); ++i) {
      crc ^= big_png[i];
      for (int b = 0; b < 8; ++b) {
        crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
      }
    }
    crc ^= 0xFFFFFFFFu;
    big_png.push_back(static_cast<std::uint8_t>((crc >> 24) & 0xFFu));
    big_png.push_back(static_cast<std::uint8_t>((crc >> 16) & 0xFFu));
    big_png.push_back(static_cast<std::uint8_t>((crc >> 8) & 0xFFu));
    big_png.push_back(static_cast<std::uint8_t>(crc & 0xFFu));
    write_bytes(td.path / "oversize.png", big_png);
    EXPECT_TRUE(!png_io::load_argb_png(td.path / "oversize.png", rw, rh, loaded));
  }

  // ThreadPool: parallel_for, nested re-entrancy, exception propagation, enqueue
  EXPECT_TRUE(ThreadPool::default_thread_count() >= 4u);
  {
    ThreadPool pool(4);
    EXPECT_EQ(pool.size(), 4u);
    std::vector<int> vals(200, 0);
    pool.parallel_for(0, 200, 8, [&](int a, int b) {
      EXPECT_TRUE(ThreadPool::in_pool_work());
      for (int i = a; i < b; ++i) {
        vals[static_cast<std::size_t>(i)] = i * 3 + 1;
      }
      // Nested call must run inline without deadlock
      int nested_sum = 0;
      pool.parallel_for(0, 8, 2, [&](int x, int y) {
        for (int j = x; j < y; ++j) nested_sum += j;
      });
      EXPECT_EQ(nested_sum, 28);
    });
    for (int i = 0; i < 200; ++i) {
      EXPECT_EQ(vals[static_cast<std::size_t>(i)], i * 3 + 1);
    }

    // Exception propagation
    bool caught = false;
    try {
      pool.parallel_for(0, 32, 4, [](int a, int) {
        if (a == 8) throw std::runtime_error("chunk_err");
      });
    } catch (const std::runtime_error&) {
      caught = true;
    }
    EXPECT_TRUE(caught);

    // Enqueue background jobs (including a throwing job that must not terminate)
    std::atomic<int> done_jobs{0};
    pool.enqueue([]() { throw std::runtime_error("async_ignored"); });
    for (int i = 0; i < 10; ++i) {
      pool.enqueue([&]() { done_jobs.fetch_add(1, std::memory_order_relaxed); });
    }
    const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (done_jobs.load() < 10 && std::chrono::steady_clock::now() < dl) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(done_jobs.load(), 10);

    // Concurrent external parallel_for callers exercise dispatch_mutex_ under TSan
    std::atomic<int> par_sum{0};
    std::thread t1([&]() {
      for (int r = 0; r < 16; ++r) {
        pool.parallel_for(0, 64, 8, [&](int a, int b) {
          par_sum.fetch_add(b - a, std::memory_order_relaxed);
        });
      }
    });
    std::thread t2([&]() {
      for (int r = 0; r < 16; ++r) {
        pool.parallel_for(0, 64, 8, [&](int a, int b) {
          par_sum.fetch_add(b - a, std::memory_order_relaxed);
        });
      }
    });
    t1.join();
    t2.join();
    EXPECT_EQ(par_sum.load(), 2 * 16 * 64);
  }
  {
    ThreadPool single(1);
    int total = 0;
    single.parallel_for(0, 10, 2, [&](int a, int b) { total += (b - a); });
    EXPECT_EQ(total, 10);
  }

  // simd_blend: exhaustive div255 + scalar vs active (AVX2) parity
  std::vector<std::uint16_t> in_v(65536), out_s(65536), out_a(65536);
  for (std::size_t i = 0; i < 65536; ++i) {
    in_v[i] = static_cast<std::uint16_t>(i);
    EXPECT_EQ(simd::div255(static_cast<std::uint32_t>(i)),
              static_cast<std::uint32_t>(i / 255u));
  }
  simd::div255_batch(simd::SimdLevel::Scalar, in_v.data(), out_s.data(), 65536);
  simd::div255_batch(simd::detected_level(), in_v.data(), out_a.data(), 65536);
  EXPECT_TRUE(out_s == out_a);
  EXPECT_TRUE(simd::level_name(simd::SimdLevel::Scalar) != nullptr);
  EXPECT_TRUE(simd::level_name(simd::SimdLevel::Avx2) != nullptr);

  {
    simd::ScopedLevelOverride ov(simd::SimdLevel::Scalar);
    EXPECT_EQ(static_cast<int>(simd::active_level()),
              static_cast<int>(simd::SimdLevel::Scalar));
  }

  auto grade_cb = [](const void*, std::uint32_t rgb) -> std::uint32_t {
    return (rgb ^ 0x00112233u) & 0x00FFFFFFu;
  };
  simd::GradeFn grade{grade_cb, nullptr};

  for (int n : {0, 1, 7, 8, 15, 16, 33, 64}) {
    std::vector<std::uint32_t> dst_s(static_cast<std::size_t>(n), 0xFF336699u);
    std::vector<std::uint32_t> dst_a = dst_s;
    std::vector<std::uint32_t> src(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
      std::uint8_t a = static_cast<std::uint8_t>((i * 37) & 0xFF);
      if (i % 5 == 0) a = 0;
      if (i % 7 == 0) a = 255;
      src[static_cast<std::size_t>(i)] =
          (static_cast<std::uint32_t>(a) << 24) |
          static_cast<std::uint32_t>(((i * 53) & 0xFF) << 16) |
          static_cast<std::uint32_t>(((i * 97) & 0xFF) << 8) |
          static_cast<std::uint32_t>((i * 131) & 0xFF);
    }
    simd::blend_row_4x(simd::SimdLevel::Scalar, dst_s.data(), src.data(), n,
                       nullptr);
    simd::blend_row_4x(simd::detected_level(), dst_a.data(), src.data(), n,
                       nullptr);
    EXPECT_TRUE(dst_s == dst_a);

    simd::blend_row_4x(simd::SimdLevel::Scalar, dst_s.data(), src.data(), n,
                       &grade);
    simd::blend_row_4x(simd::detected_level(), dst_a.data(), src.data(), n,
                       &grade);
    EXPECT_TRUE(dst_s == dst_a);
  }

  // AVX2 all-transparent (alpha==0) and all-opaque (alpha==255) 8-pixel fast paths
  // plus grade callback returning non-zero high alpha bits (must be masked to 0x00FFFFFF).
  {
    auto dirty_alpha_grade_cb = [](const void*, std::uint32_t rgb) -> std::uint32_t {
      return 0xAA000000u | ((rgb ^ 0x00123456u) & 0x00FFFFFFu);
    };
    simd::GradeFn dirty_grade{dirty_alpha_grade_cb, nullptr};
    for (std::uint32_t alpha : {0u, 255u, 128u}) {
      std::vector<std::uint32_t> src(24);
      for (std::size_t i = 0; i < src.size(); ++i) {
        src[i] = (alpha << 24) | static_cast<std::uint32_t>(((i * 37u) << 16) | ((i * 73u) << 8) | (i * 11u));
      }
      std::vector<std::uint32_t> dst_s(24, 0xFF335577u);
      std::vector<std::uint32_t> dst_a = dst_s;
      simd::blend_row_4x(simd::SimdLevel::Scalar, dst_s.data(), src.data(), 24, &dirty_grade);
      simd::blend_row_4x(simd::detected_level(), dst_a.data(), src.data(), 24, &dirty_grade);
      EXPECT_TRUE(dst_s == dst_a);
      for (std::uint32_t px : dst_a) {
        EXPECT_EQ(px >> 24, 0xFFu);
      }
    }
  }

  for (int ds : {1, 2, 4}) {
    const int n = 19;
    const int stride = n * ds + 4;
    std::vector<std::uint32_t> hd(static_cast<std::size_t>(ds * stride));
    for (std::size_t i = 0; i < hd.size(); ++i) {
      const std::uint8_t a = (i % 11 == 0) ? 0u : static_cast<std::uint8_t>((i * 29) & 0xFF);
      hd[i] = (static_cast<std::uint32_t>(a) << 24) |
              static_cast<std::uint32_t>((i * 17u) & 0x00FFFFFFu);
    }
    std::vector<std::uint32_t> dst_s(static_cast<std::size_t>(n), 0xFF204060u);
    std::vector<std::uint32_t> dst_a = dst_s;
    simd::blend_row_box(simd::SimdLevel::Scalar, dst_s.data(), hd.data(),
                        stride, ds, n, nullptr);
    simd::blend_row_box(simd::detected_level(), dst_a.data(), hd.data(), stride,
                        ds, n, nullptr);
    EXPECT_TRUE(dst_s == dst_a);

    simd::blend_row_box(simd::SimdLevel::Scalar, dst_s.data(), hd.data(),
                        stride, ds, n, &grade);
    simd::blend_row_box(simd::detected_level(), dst_a.data(), hd.data(), stride,
                        ds, n, &grade);
    EXPECT_TRUE(dst_s == dst_a);
  }
  // blend_row_box edge cases: ds <= 0, n < 0, and avg_a == 0 && cnt_a > 0 rounding boundary
  {
    std::vector<std::uint32_t> hd(4 * 32, 0u);
    hd[0] = 0x01FFFFFFu;  // 1 of 16 subpixels has alpha=1 -> sum_a=1, avg_a=0, cnt_a=1
    std::vector<std::uint32_t> dst_s(8, 0xFF112233u);
    std::vector<std::uint32_t> dst_a = dst_s;
    simd::blend_row_box(simd::SimdLevel::Scalar, dst_s.data(), hd.data(), 32, 4, 8, nullptr);
    simd::blend_row_box(simd::detected_level(), dst_a.data(), hd.data(), 32, 4, 8, nullptr);
    EXPECT_TRUE(dst_s == dst_a);
    EXPECT_EQ(dst_a[0], 0xFF112233u);
    simd::blend_row_box(simd::detected_level(), dst_a.data(), hd.data(), 32, 0, 8, nullptr);
    simd::blend_row_box(simd::detected_level(), dst_a.data(), hd.data(), 32, -2, 8, nullptr);
    simd::blend_row_box(simd::detected_level(), dst_a.data(), hd.data(), 32, 2, -4, nullptr);
    EXPECT_EQ(dst_a[0], 0xFF112233u);
  }

  // win32_platform helpers (isolated from real user $HOME / %LOCALAPPDATA%)
  win32_platform::init_process();
  win32_platform::attach_parent_console_if_needed();
  win32_platform::show_error_dialog("t", "m");
  char arg0[] = "pal-linux";
  char arg1[] = "--help";
  char* argv[] = {arg0, arg1};
  const auto uargs = win32_platform::get_utf8_args(2, argv);
  EXPECT_EQ(uargs.size(), 2u);
  EXPECT_EQ(uargs[1], "--help");
  EXPECT_TRUE(!win32_platform::get_executable_path("pal-linux").empty());
  EXPECT_TRUE(win32_platform::is_directory_writable(td.path));
  EXPECT_TRUE(win32_platform::is_game_dir_writable(td.path));
  EXPECT_TRUE(!win32_platform::is_directory_writable(td.path / "nonexistent"));

  // get_env_path & read-only save slot rejection (1.RPG..5.RPG)
  {
    const auto env_dir = td.path / "env_probe";
    const std::string env_dir_u8 = util::path_to_utf8(env_dir);
    ScopedEnvVar ev("PAL_TEST_ENV_PATH_PROBE", env_dir_u8.c_str());
    const auto got_env = win32_platform::get_env_path("PAL_TEST_ENV_PATH_PROBE");
    EXPECT_TRUE(got_env.has_value());
    EXPECT_EQ(util::path_to_utf8(*got_env), env_dir_u8);
    EXPECT_TRUE(!win32_platform::get_env_path("PAL_TEST_ENV_PATH_MISSING_XYZ").has_value());
  }
#ifndef _WIN32
  if (geteuid() != 0) {
    for (const char* slot_name : {"1.RPG", "5.RPG"}) {
      const auto ro_dir = td.path / (std::string("ro_") + slot_name);
      std::filesystem::create_directories(ro_dir);
      const auto slot_path = ro_dir / slot_name;
      write_bytes(slot_path, {1, 2, 3, 4});
      std::filesystem::permissions(
          slot_path, std::filesystem::perms::owner_read,
          std::filesystem::perm_options::replace);
      EXPECT_TRUE(!win32_platform::is_directory_writable(ro_dir));
      std::filesystem::permissions(
          slot_path,
          std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
          std::filesystem::perm_options::replace);
    }
  }
#endif
  // select_user_save_dir precedence, fallback, and game_dir exclusion (fully isolated!)
  {
    const auto iso_xdg = td.path / "iso_xdg";
    const auto iso_home = td.path / "iso_home";
    const auto iso_exe = td.path / "iso_exe";
    const auto iso_game = td.path / "iso_game";
    const auto blocker = td.path / "not_a_dir_file";
    std::filesystem::create_directories(iso_xdg);
    std::filesystem::create_directories(iso_home);
    std::filesystem::create_directories(iso_exe);
    std::filesystem::create_directories(iso_game);
    write_bytes(blocker, {'x'});
#ifdef _WIN32
    const std::string xdg_u8 = util::path_to_utf8(iso_xdg);
    ScopedEnvVar e_la("LOCALAPPDATA", xdg_u8.c_str());
    const auto save_d = win32_platform::select_user_save_dir(iso_exe, iso_game);
    EXPECT_TRUE(!save_d.empty());
    EXPECT_EQ(save_d, iso_xdg / "PAL" / "saves");
#else
    const std::string xdg_u8 = util::path_to_utf8(iso_xdg);
    const std::string home_u8 = util::path_to_utf8(iso_home);
    const std::string blk_u8 = util::path_to_utf8(blocker);
    {
      ScopedEnvVar e_xdg("XDG_DATA_HOME", xdg_u8.c_str());
      ScopedEnvVar e_home("HOME", home_u8.c_str());
      const auto save_d = win32_platform::select_user_save_dir(iso_exe, iso_game);
      EXPECT_EQ(save_d, iso_xdg / "pal" / "saves");
    }
    {
      ScopedEnvVar e_xdg("XDG_DATA_HOME", nullptr);
      ScopedEnvVar e_home("HOME", home_u8.c_str());
      const auto save_d = win32_platform::select_user_save_dir(iso_exe, iso_game);
      EXPECT_EQ(save_d, iso_home / ".local" / "share" / "pal" / "saves");
    }
    {
      ScopedEnvVar e_xdg("XDG_DATA_HOME", blk_u8.c_str());
      ScopedEnvVar e_home("HOME", blk_u8.c_str());
      const auto save_fb = win32_platform::select_user_save_dir(iso_exe, iso_game);
      EXPECT_EQ(save_fb, iso_exe / "saves");
      // Must refuse exe_dir/saves when exe_dir == game_dir
      const auto save_blocked = win32_platform::select_user_save_dir(iso_game, iso_game);
      EXPECT_TRUE(save_blocked.empty());
    }
#endif
  }
}

// ============================================================================
// 2. Game manifest, EmbeddedGameVfs, and CaseInsensitiveVfs
// ============================================================================
void test_manifest_and_vfs() {
  using namespace pal;

  // SHA-256 known vectors
  EXPECT_EQ(sha256_hex({}),
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  const std::array<std::uint8_t, 3> abc = {'a', 'b', 'c'};
  EXPECT_EQ(sha256_hex(abc),
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  EXPECT_EQ(immutable_game_manifest().size(), 22u);
  EXPECT_EQ(supported_exe_manifest().size(), 4u);

  TempDir td("pal_vfs");
  const auto empty_dir = td.path / "empty";
  std::filesystem::create_directories(empty_dir);
  auto check = resolve_and_verify_game_dir(util::path_to_utf8(empty_dir),
                                           td.path / "pal-linux");
  EXPECT_TRUE(!check.ok);
  EXPECT_TRUE(!check.errors.empty());

  // Size mismatch detection
  write_bytes(empty_dir / "ABC.MKF", {1, 2, 3});
  auto check2 = resolve_and_verify_game_dir(util::path_to_utf8(empty_dir),
                                            td.path / "pal-linux");
  EXPECT_TRUE(!check2.ok);

  // EmbeddedGameVfs pack/unpack + integrity rejections
  EXPECT_TRUE(builtin_embedded_game_archive() == nullptr);
  std::vector<EmbeddedRawFile> raw_files = {
      {"PAL!.EXE", {0x4D, 0x5A, 0x01, 0x02, 0x03}},
      {"SETUP.DAT", std::vector<std::uint8_t>(20, 0x01)},
  };
  EmbeddedGameVfs::OwnedPackedArchive packed;
  std::string err;
  EXPECT_TRUE(EmbeddedGameVfs::pack_raw_files(raw_files, packed, &err));
  auto evfs = EmbeddedGameVfs::from_packed(packed.view, &err);
  EXPECT_TRUE(evfs != nullptr);
  EXPECT_EQ(evfs->file_count(), 2u);
  EXPECT_EQ(evfs->total_bytes(), 25u);
  EXPECT_TRUE(evfs->contains_file("pal!.exe"));
  EXPECT_EQ(evfs->find_file("SETUP.DAT").size(), 20u);
  EXPECT_EQ(evfs->entries().size(), 2u);

  // Corrupt CRC32 must fail
  EmbeddedPackedArchive bad_crc = packed.view;
  bad_crc.uncompressed_crc32 ^= 0x12345678u;
  EXPECT_TRUE(EmbeddedGameVfs::from_packed(bad_crc, &err) == nullptr);

  // Raw files invalid name / duplicate
  std::vector<EmbeddedRawFile> bad_raw = {{"../evil.exe", {1}}};
  EXPECT_TRUE(EmbeddedGameVfs::from_raw_files(bad_raw, &err) == nullptr);
  std::vector<EmbeddedRawFile> dup_raw = {{"A.DAT", {1}}, {"a.dat", {2}}};
  EXPECT_TRUE(EmbeddedGameVfs::from_raw_files(dup_raw, &err) == nullptr);

  // CaseInsensitiveVfs: read/write CoW isolation, security traversal, overrides,
  // SETUP.DAT normalization, bookmark staging
  const auto game_dir = td.path / "game";
  const auto save_dir = td.path / "saves";
  std::filesystem::create_directories(game_dir / "SAVES");
  std::filesystem::create_directories(save_dir);
  write_bytes(game_dir / "TEST.DAT", {10, 20, 30, 40});
  write_bytes(game_dir / "SAVES" / "7.rpg", {0xAA, 0xBB, 0xCC, 0xDD});

  CaseInsensitiveVfs vfs(game_dir, save_dir);
  EXPECT_EQ(CaseInsensitiveVfs::normalize_dos_relpath("C:\\foo\\bar.dat "),
            "foo/bar.dat");
  EXPECT_EQ(CaseInsensitiveVfs::dos_basename_upper("C:\\dir\\1.rpg"), "1.RPG");
  EXPECT_TRUE(vfs.resolve_for_read("test.dat").has_value());
  EXPECT_TRUE(!vfs.resolve_for_read("../escape.dat").has_value());
  EXPECT_TRUE(!vfs.resolve_for_read("CON").has_value());
  EXPECT_TRUE(!vfs.resolve_for_write("../bad.rpg", true).has_value());
  EXPECT_TRUE(!vfs.resolve_for_write("NUL", true).has_value());
  EXPECT_TRUE(!vfs.resolve_for_write("sub/1.rpg", true).has_value());

  // Write lands in save_dir, never in game_dir
  auto wpath = vfs.resolve_for_write("1.RPG", true);
  EXPECT_TRUE(wpath.has_value());
  EXPECT_EQ(wpath->parent_path(), save_dir);

  // Memory override & SETUP.DAT normalization
  vfs.ensure_opl_sb_setup_override();
  std::vector<std::uint8_t> setup_bytes;
  EXPECT_TRUE(vfs.read_all_bytes("SETUP.DAT", setup_bytes));
  EXPECT_EQ(setup_bytes.size(), 20u);
  EXPECT_EQ(setup_bytes[8], 1u);
  EXPECT_EQ(setup_bytes[10], 1u);
  EXPECT_EQ(setup_bytes[12], 7u);
  EXPECT_EQ(setup_bytes[14], 0x20u);
  EXPECT_EQ(setup_bytes[15], 0x02u);

  // Stage bookmark save 7 -> virtual 1.RPG
  EXPECT_TRUE(vfs.stage_bookmark_save("7", &err));
  std::vector<std::uint8_t> staged;
  EXPECT_TRUE(vfs.read_all_bytes("1.RPG", staged));
  EXPECT_EQ(staged.size(), 4u);
  EXPECT_EQ(staged[0], 0xAAu);
  EXPECT_TRUE(!vfs.stage_bookmark_save("999", &err));
  EXPECT_TRUE(!vfs.stage_bookmark_save("", &err));

  // resolve_existing_in_write_dir stays strictly inside save_dir
  write_bytes(save_dir / "TMP.SAV", {1, 2});
  EXPECT_TRUE(vfs.resolve_existing_in_write_dir("tmp.sav").has_value());
  EXPECT_TRUE(!vfs.resolve_existing_in_write_dir("TEST.DAT").has_value());
  EXPECT_TRUE(CaseInsensitiveVfs::is_emm_device("EMMXXXX0"));
  EXPECT_TRUE(CaseInsensitiveVfs::is_nul_or_con_device("NUL"));
  EXPECT_TRUE(CaseInsensitiveVfs::is_rejected_device("COM1"));

  // Embedded VFS fallback inside CaseInsensitiveVfs
  CaseInsensitiveVfs vfs_emb({}, save_dir, evfs);
  EXPECT_TRUE(vfs_emb.resolve_embedded_for_read("pal!.exe").has_value());
  const auto matches = vfs_emb.find_matching("*.EXE");
  EXPECT_EQ(matches.size(), 1u);

  // VFS security & edge-case regressions
  EXPECT_EQ(CaseInsensitiveVfs::normalize_dos_relpath(".//test.dat"), "test.dat");
  EXPECT_TRUE(vfs.resolve_for_read(".//test.dat").has_value());
  EXPECT_TRUE(!vfs.resolve_for_read("..\\escape.dat").has_value());
  EXPECT_TRUE(!vfs.resolve_for_read("C:\\..\\escape.dat").has_value());
  EXPECT_TRUE(!vfs.resolve_for_read("a/../../escape.dat").has_value());
  EXPECT_TRUE(!vfs.resolve_for_read("\\\\srv\\share\\f.dat").has_value());
  EXPECT_TRUE(!vfs.resolve_for_read("/etc/passwd").has_value());
  EXPECT_TRUE(!vfs.resolve_for_read("foo:bar").has_value());
  EXPECT_TRUE(!vfs.resolve_for_read("SUB/CON.TXT").has_value());
  EXPECT_TRUE(!vfs.resolve_for_read("PRN.RPG").has_value());
  EXPECT_TRUE(!vfs.resolve_for_read("CLOCK$").has_value());
  EXPECT_TRUE(!vfs.resolve_for_read("MS$KANJI").has_value());
  EXPECT_TRUE(!vfs.resolve_for_read("\x01.dat").has_value());
  EXPECT_TRUE(!vfs.resolve_for_read("\xC3\xA9.dat").has_value());
  EXPECT_TRUE(!vfs.resolve_for_write("file.", true).has_value());
  EXPECT_TRUE(!vfs.resolve_for_write("file ", true).has_value());
  EXPECT_TRUE(!vfs.resolve_for_write("foo:bar", true).has_value());
  EXPECT_TRUE(!vfs.resolve_for_write("\xC3\xA9.rpg", true).has_value());
  // Directory open/read rejection
  EXPECT_TRUE(!vfs.resolve_for_read("SAVES").has_value());
  std::vector<std::uint8_t> dir_bytes;
  EXPECT_TRUE(!vfs.read_all_bytes("SAVES", dir_bytes));
  // Save-dir isolation via std::filesystem::equivalent
  EXPECT_TRUE(vfs.has_isolated_save_dir());
  CaseInsensitiveVfs vfs_same(game_dir, game_dir / ".");
  EXPECT_TRUE(!vfs_same.has_isolated_save_dir());
  // find_matching trailing '?' wildcard + invalid pattern rejection
  EXPECT_EQ(vfs.find_matching("TEST.DA?").size(), 1u);
  EXPECT_EQ(vfs.find_matching("TEST.DAT?").size(), 1u);
  EXPECT_TRUE(vfs.find_matching("bad:pat").empty());
  EXPECT_TRUE(vfs.find_matching("../test.*").empty());
  EXPECT_TRUE(!vfs.find_matching("").empty());
  // Explicit missing --game-dir must NOT fall back to CWD/exe_dir
  {
    const auto missing_check =
        resolve_and_verify_game_dir(util::path_to_utf8(td.path / "no_such_game"),
                                    td.path / "pal-linux");
    EXPECT_TRUE(!missing_check.ok);
  }
#ifndef _WIN32
  // Symlink rejection: read, subdir, manifest, and memory-override write materialization
  {
    const auto secret_file = td.path / "outside_secret.txt";
    write_bytes(secret_file, {'S', 'E', 'C', 'R', 'E', 'T'});
    std::error_code ec;
    std::filesystem::create_symlink(secret_file, game_dir / "LINK.DAT", ec);
    if (!ec) {
      EXPECT_TRUE(!vfs.resolve_for_read("LINK.DAT").has_value());
      const auto ext_dir = td.path / "outside_dir";
      std::filesystem::create_directories(ext_dir);
      write_bytes(ext_dir / "IN.DAT", {1, 2});
      std::filesystem::create_symlink(ext_dir, game_dir / "LDIR", ec);
      EXPECT_TRUE(!vfs.resolve_for_read("LDIR/IN.DAT").has_value());

      // Symlink at save_dir/2.RPG must NOT be overwritten when materializing a memory override
      const auto sym_save = save_dir / "2.RPG";
      std::filesystem::create_symlink(secret_file, sym_save, ec);
      vfs.set_memory_override("2.RPG", {0xDEu, 0xADu});
      EXPECT_TRUE(!vfs.resolve_for_write("2.RPG", false).has_value());
      EXPECT_TRUE(vfs.resolve_memory_override("2.RPG").has_value());
      // Verify outside_secret.txt was untouched
      std::ifstream sifs(secret_file, std::ios::binary);
      std::string content((std::istreambuf_iterator<char>(sifs)),
                          std::istreambuf_iterator<char>());
      EXPECT_EQ(content, "SECRET");
    }
  }
#endif
  // EmbeddedGameVfs::from_packed metadata & overflow/zip-bomb guards
  {
    static const std::uint8_t dummy_z[2] = {0x78u, 0x9Cu};
    static const EmbeddedFileDesc dummy_f = {"PAL!.EXE", 0u, 1u};
    EmbeddedPackedArchive over_files{
        .compressed_data = dummy_z,
        .compressed_size = sizeof(dummy_z),
        .uncompressed_size = 1u,
        .uncompressed_crc32 = 0u,
        .files = &dummy_f,
        .file_count = 65537u,
    };
    EXPECT_TRUE(EmbeddedGameVfs::from_packed(over_files, &err) == nullptr);

    EmbeddedPackedArchive over_bytes = over_files;
    over_bytes.file_count = 1u;
    over_bytes.uncompressed_size = (256u * 1024u * 1024u) + 1u;
    EXPECT_TRUE(EmbeddedGameVfs::from_packed(over_bytes, &err) == nullptr);

    // Valid zlib stream for 4 bytes ("ABCD"), CRC32 = 0xDB1720A5
    // Test: (a) claimed uncompressed_size mismatch, (b) offset+size uint32 wrap
    static const std::uint8_t z_abcd[] = {
        0x78u, 0x9Cu, 0x73u, 0x74u, 0x72u, 0x76u, 0x01u, 0x00u,
        0x02u, 0x1Au, 0x01u, 0x0Bu,
    };
    EmbeddedPackedArchive mismatch_len{
        .compressed_data = z_abcd,
        .compressed_size = sizeof(z_abcd),
        .uncompressed_size = 2u,  // Too small -> Z_BUF_ERROR
        .uncompressed_crc32 = 0xDB1720A5u,
        .files = &dummy_f,
        .file_count = 1u,
    };
    EXPECT_TRUE(EmbeddedGameVfs::from_packed(mismatch_len, &err) == nullptr);

    static const EmbeddedFileDesc wrap_f = {"PAL!.EXE", 0xFFFFFFF0u, 32u};
    EmbeddedPackedArchive wrap_arc{
        .compressed_data = z_abcd,
        .compressed_size = sizeof(z_abcd),
        .uncompressed_size = 4u,
        .uncompressed_crc32 = 0xDB1720A5u,
        .files = &wrap_f,
        .file_count = 1u,
    };
    EXPECT_TRUE(EmbeddedGameVfs::from_packed(wrap_arc, &err) == nullptr);
  }
}

// ============================================================================
// 3. XMS 2.0/3.0, LIM EMS 4.0, Keyboard8042, and MouseHle
// ============================================================================
void test_xms_ems_input() {
  using namespace pal;

  // XmsManager via X86Machine
  X86Machine m;
  auto* e = m.emu();

  // INT 2Fh AX=4300h & 4310h
  e->x86.R_AX = 0x4300u;
  EXPECT_TRUE(m.xms().handle_int2f(e));
  EXPECT_EQ(e->x86.R_AL, 0x80u);
  e->x86.R_AX = 0x4310u;
  EXPECT_TRUE(m.xms().handle_int2f(e));
  EXPECT_EQ(e->x86.R_ES, XmsManager::kEntrySeg);
  EXPECT_EQ(e->x86.R_BX, XmsManager::kEntryOff);

  // Version (AH=00h)
  e->x86.R_AH = 0x00u;
  m.xms().handle_xms_call(e);
  EXPECT_EQ(e->x86.R_AX, 0x0300u);

  // HMA (AH=01h/02h)
  e->x86.R_AH = 0x01u;
  e->x86.R_DX = 0xFFFFu;
  m.xms().handle_xms_call(e);
  EXPECT_EQ(e->x86.R_AX, 1u);
  e->x86.R_AH = 0x02u;
  m.xms().handle_xms_call(e);
  EXPECT_EQ(e->x86.R_AX, 1u);

  // A20 enable/disable/query (AH=03h..07h)
  EXPECT_TRUE(!m.xms().a20_enabled());
  e->x86.R_AH = 0x03u;
  m.xms().handle_xms_call(e);
  EXPECT_TRUE(m.xms().a20_enabled());
  e->x86.R_AH = 0x07u;
  m.xms().handle_xms_call(e);
  EXPECT_EQ(e->x86.R_AX, 1u);
  e->x86.R_AH = 0x04u;
  m.xms().handle_xms_call(e);
  EXPECT_TRUE(!m.xms().a20_enabled());
  e->x86.R_AH = 0x05u;
  m.xms().handle_xms_call(e);
  EXPECT_TRUE(m.xms().a20_enabled());
  e->x86.R_AH = 0x06u;
  m.xms().handle_xms_call(e);
  EXPECT_TRUE(!m.xms().a20_enabled());

  // Query free KB (AH=08h): must be positive signed int16_t (16384 <= 32767)
  e->x86.R_AH = 0x08u;
  m.xms().handle_xms_call(e);
  EXPECT_EQ(e->x86.R_AX, 16384u);
  EXPECT_EQ(e->x86.R_DX, 16384u);

  // Alloc (AH=09h), Lock (0Ch), Get info (0Eh), Resize (0Fh), Move (0Bh), Unlock (0Dh), Free (0Ah)
  e->x86.R_AH = 0x09u;
  e->x86.R_DX = 64u;
  m.xms().handle_xms_call(e);
  EXPECT_EQ(e->x86.R_AX, 1u);
  const std::uint16_t h1 = e->x86.R_DX;
  EXPECT_EQ(m.xms().free_kb(), 16384u - 64u);

  e->x86.R_AH = 0x09u;
  e->x86.R_DX = 64u;
  m.xms().handle_xms_call(e);
  const std::uint16_t h2 = e->x86.R_DX;

  // Fill conventional RAM at 0x2000:0000 and move 1024 bytes -> h1 -> h2 -> 0x2000:0800
  for (int i = 0; i < 1024; ++i) {
    m.guest_ram()[0x20000 + i] = static_cast<std::uint8_t>((i * 13 + 7) & 0xFF);
  }
  auto write_xms_move = [&](std::uint32_t len, std::uint16_t sh,
                            std::uint32_t soff, std::uint16_t dh,
                            std::uint32_t doff) {
    std::uint8_t* p = m.guest_ram() + 0x21000u;
    write_le32(p + 0, len);
    write_le16(p + 4, sh);
    write_le32(p + 6, soff);
    write_le16(p + 10, dh);
    write_le32(p + 12, doff);
    x86emu_set_seg_register(e, e->x86.R_DS_SEL, 0x2100u);
    e->x86.R_SI = 0x0000u;
    e->x86.R_AH = 0x0Bu;
    m.xms().handle_xms_call(e);
  };
  write_xms_move(1024u, 0u, (0x2000u << 16) | 0x0000u, h1, 0u);
  EXPECT_EQ(e->x86.R_AX, 1u);
  write_xms_move(1024u, h1, 0u, h2, 256u);
  EXPECT_EQ(e->x86.R_AX, 1u);
  write_xms_move(1024u, h2, 256u, 0u, (0x2000u << 16) | 0x0800u);
  EXPECT_EQ(e->x86.R_AX, 1u);
  EXPECT_EQ(std::memcmp(m.guest_ram() + 0x20000u, m.guest_ram() + 0x20800u, 1024u), 0);

  // Lock/Unlock/Info/Resize/Free
  e->x86.R_AH = 0x0Cu;
  e->x86.R_DX = h1;
  m.xms().handle_xms_call(e);
  EXPECT_EQ(e->x86.R_AX, 1u);
  e->x86.R_AH = 0x0Eu;
  e->x86.R_DX = h1;
  m.xms().handle_xms_call(e);
  EXPECT_EQ(e->x86.R_AX, 1u);
  EXPECT_EQ(e->x86.R_BH, 1u);
  e->x86.R_AH = 0x0Du;
  e->x86.R_DX = h1;
  m.xms().handle_xms_call(e);
  EXPECT_EQ(e->x86.R_AX, 1u);
  e->x86.R_AH = 0x0Fu;
  e->x86.R_DX = h1;
  e->x86.R_BX = 128u;
  m.xms().handle_xms_call(e);
  EXPECT_EQ(e->x86.R_AX, 1u);
  e->x86.R_AH = 0x0Au;
  e->x86.R_DX = h1;
  m.xms().handle_xms_call(e);
  EXPECT_EQ(e->x86.R_AX, 1u);
  e->x86.R_AH = 0x0Au;
  e->x86.R_DX = h2;
  m.xms().handle_xms_call(e);
  EXPECT_EQ(e->x86.R_AX, 1u);
  EXPECT_EQ(m.xms().free_kb(), 16384u);

  // EMS 4.0 basic conformance
  EXPECT_EQ(std::memcmp(m.guest_ram() + (EmsManager::kDeviceHeaderSeg << 4) + 0x0A,
                        "EMMXXXX0", 8),
            0);
  e->x86.R_AH = 0x40u;
  m.ems().handle_int67(e);
  EXPECT_EQ(e->x86.R_AH, 0x00u);
  e->x86.R_AH = 0x41u;
  m.ems().handle_int67(e);
  EXPECT_EQ(e->x86.R_BX, EmsManager::kPageFrameSeg);
  e->x86.R_AH = 0x42u;
  m.ems().handle_int67(e);
  EXPECT_EQ(e->x86.R_DX, EmsManager::kTotalLogicalPages);
  e->x86.R_AH = 0x43u;
  e->x86.R_BX = 4u;
  m.ems().handle_int67(e);
  EXPECT_EQ(e->x86.R_AH, 0x00u);
  const std::uint16_t eh = e->x86.R_DX;
  e->x86.R_AX = 0x4400u;
  e->x86.R_BX = 0u;
  e->x86.R_DX = eh;
  m.ems().handle_int67(e);
  EXPECT_EQ(e->x86.R_AH, 0x00u);
  e->x86.R_AH = 0x47u;
  e->x86.R_DX = eh;
  m.ems().handle_int67(e);
  e->x86.R_AH = 0x48u;
  e->x86.R_DX = eh;
  m.ems().handle_int67(e);
  e->x86.R_AH = 0x45u;
  e->x86.R_DX = eh;
  m.ems().handle_int67(e);
  EXPECT_EQ(e->x86.R_AH, 0x00u);
  EXPECT_EQ(m.ems().free_pages(), EmsManager::kTotalLogicalPages);

  // Keyboard8042: 1-byte XT Set 1, no 0xE0, Shift tracking, release_all_keys
  Keyboard8042 kbd;
  kbd.push_scancode(0x2Au, true);  // Left Shift
  EXPECT_TRUE(kbd.left_shift_down());
  EXPECT_TRUE(kbd.has_pending_scancode());
  std::uint8_t sc = 0;
  EXPECT_TRUE(kbd.pop_for_irq1(sc));
  EXPECT_EQ(sc, 0x2Au);
  EXPECT_EQ(kbd.port_in8(0x0064u) & 0x01u, 1u);
  EXPECT_EQ(kbd.port_in8(0x0060u), 0x2Au);
  kbd.push_scancode(0x48u, true);  // Up arrow
  kbd.release_all_keys();
  EXPECT_TRUE(!kbd.left_shift_down());
  EXPECT_EQ(Keyboard8042::scancode_to_ascii(0x1Eu, false), static_cast<std::uint8_t>('a'));
  EXPECT_EQ(Keyboard8042::scancode_to_ascii(0x1Eu, true), static_cast<std::uint8_t>('A'));
  EXPECT_EQ(Keyboard8042::scancode_to_ascii(0x39u, false), static_cast<std::uint8_t>(' '));
  EXPECT_EQ(Keyboard8042::scancode_to_ascii(0x1Cu, false), 0x0Du);
  EXPECT_EQ(Keyboard8042::scancode_to_ascii(0x01u, false), 0x1Bu);

  // MouseHle: Mode 13h 640x200 scaling, click latch, bounds, cursor, warp
  MouseHle mouse;
  int warp_x = -1, warp_y = -1;
  bool cursor_notified = false;
  mouse.set_warp_callback([&](int x, int y) { warp_x = x; warp_y = y; });
  mouse.set_cursor_callback([&](const DosCursorShape&, bool) { cursor_notified = true; });
  bool poll = false;
  e->x86.R_AX = 0x0000u;
  mouse.handle_int33(e, poll);
  EXPECT_EQ(e->x86.R_AX, 0xFFFFu);
  e->x86.R_AX = 0x0001u;
  mouse.handle_int33(e, poll);
  EXPECT_TRUE(mouse.cursor_visible());
  EXPECT_TRUE(cursor_notified);
  mouse.set_screen_position(160, 100);
  EXPECT_EQ(mouse.x(), 320);
  EXPECT_EQ(mouse.y(), 100);
  mouse.set_button(0, true);
  mouse.set_button(0, false);
  e->x86.R_AX = 0x0003u;
  mouse.handle_int33(e, poll);
  EXPECT_EQ(e->x86.R_BX & 1u, 1u);  // Latched click!
  EXPECT_EQ(e->x86.R_CX, 320u);
  EXPECT_EQ(e->x86.R_DX, 100u);
  e->x86.R_AX = 0x0004u;
  e->x86.R_CX = 200u;
  e->x86.R_DX = 80u;
  mouse.handle_int33(e, poll);
  EXPECT_EQ(warp_x, 100);
  EXPECT_EQ(warp_y, 80);
  e->x86.R_AX = 0x0005u;
  e->x86.R_BX = 0u;
  mouse.handle_int33(e, poll);
  EXPECT_EQ(e->x86.R_BX, 1u);
  e->x86.R_AX = 0x0006u;
  e->x86.R_BX = 0u;
  mouse.handle_int33(e, poll);
  EXPECT_EQ(e->x86.R_BX, 1u);
  e->x86.R_AX = 0x0002u;
  mouse.handle_int33(e, poll);
  EXPECT_TRUE(!mouse.cursor_visible());
}

// ============================================================================
// 4. VGA Mode 13h, GlyphLayer4x (all PAL styles + zero ghosting), MixedAudio
// ============================================================================
void test_video_glyphs_audio() {
  using namespace pal;

  // VgaMode13Video
  VgaMode13Video video;
  EXPECT_EQ(video.current_mode(), 0x13u);
  video.vram_write8(0, 0x11u);
  video.vram_write16(2, 0x3322u);
  video.vram_write32(4, 0x77665544u);
  EXPECT_EQ(video.vram_read8(0), 0x11u);
  EXPECT_EQ(video.vram_read16(2), 0x3322u);
  EXPECT_EQ(video.vram_read32(4), 0x77665544u);

  // DAC write/read via ports 0x3C8/0x3C9/0x3C7
  video.port_out8(0x03C8u, 10u);
  video.port_out8(0x03C9u, 63u);
  video.port_out8(0x03C9u, 32u);
  video.port_out8(0x03C9u, 0u);
  video.port_out8(0x03C7u, 10u);
  EXPECT_EQ(video.port_in8(0x03C9u), 63u);
  EXPECT_EQ(video.port_in8(0x03C9u), 32u);
  EXPECT_EQ(video.port_in8(0x03C9u), 0u);
  EXPECT_EQ(video.live_palette_argb()[10] & 0xFF0000u, 0xFF0000u);

  // CRTC 0x3D4 start address shake (0x0C/0x0D)
  video.port_out8(0x03D4u, 0x0Cu);
  video.port_out8(0x03D5u, 0x01u);
  video.port_out8(0x03D4u, 0x0Du);
  video.port_out8(0x03D5u, 0x40u);
  EXPECT_EQ(video.crtc_start_address(), 0x0140u);
  video.port_out8(0x03D4u, 0x0Cu);
  video.port_out8(0x03D5u, 0x00u);
  video.port_out8(0x03D4u, 0x0Du);
  video.port_out8(0x03D5u, 0x00u);

  // CLI-safe 0x3DA VSync toggles both 0 and 8
  bool saw_0 = false, saw_8 = false;
  for (int i = 0; i < 64; ++i) {
    const std::uint8_t st = video.port_in8(0x03DAu);
    if ((st & 0x08u) != 0u) saw_8 = true;
    else saw_0 = true;
  }
  EXPECT_TRUE(saw_0 && saw_8);
  EXPECT_TRUE(video.consume_vsync_edge());

  // INT 10h queries (0Fh, 1010h, 1015h, 1130h, 12h, 1Ah)
  std::vector<std::uint8_t> ram(65536, 0);
  std::uint16_t ax = 0x0F00u, bx = 0, cx = 0, dx = 0, es = 0, bp = 0;
  video.handle_int10(ax, bx, cx, dx, es, bp, 0, ram, 0xF000u, 0xB000u);
  EXPECT_EQ(ax & 0xFFu, 0x13u);
  ax = 0x1010u; bx = 20u; dx = 0x3F00u; cx = 0x1020u;
  video.handle_int10(ax, bx, cx, dx, es, bp, 0, ram, 0xF000u, 0xB000u);
  ax = 0x1015u; bx = 20u;
  video.handle_int10(ax, bx, cx, dx, es, bp, 0, ram, 0xF000u, 0xB000u);
  EXPECT_EQ(dx >> 8, 0x3Fu);
  ax = 0x1130u; bx = 0x0600u;
  video.handle_int10(ax, bx, cx, dx, es, bp, 0, ram, 0xF000u, 0xB000u);
  EXPECT_EQ(es, 0xF000u);
  EXPECT_EQ(bp, 0xB000u);
  EXPECT_EQ(VgaMode13Video::builtin_font_8x16().size(), 4096u);

  // GlyphLayer4x: Style 1 metallic gradient + shadow + strict zero-ghosting
  GlyphLayer4x glyphs;
  std::array<std::uint8_t, 30> big5_cross{};
  for (int r = 0; r < 15; ++r) {
    // Draw a '+' shape across rows 0..14
    const std::uint16_t row_bits = (r == 7) ? 0xFFFEu : 0x0100u;
    big5_cross[static_cast<std::size_t>(r * 2)] = static_cast<std::uint8_t>(row_bits >> 8);
    big5_cross[static_cast<std::size_t>(r * 2 + 1)] = static_cast<std::uint8_t>(row_bits & 0xFFu);
  }
  const int gx = 32, gy = 32;
  const std::uint8_t base_fg = 0x5Fu;
  // Write exact Style 1 gradient + black shadow into Mode 13h VRAM
  video.reset_mode(0x13u, true);
  for (int r = 0; r < 15; ++r) {
    const std::uint8_t row_fg =
        (r >= 6) ? static_cast<std::uint8_t>(base_fg - (r - 5)) : base_fg;
    const std::uint16_t row_bits = (r == 7) ? 0xFFFEu : 0x0100u;
    for (int c = 0; c < 15; ++c) {
      if ((row_bits >> (15 - c)) & 1u) {
        video.vram_write8(static_cast<std::uint32_t>((gy + r) * 320 + (gx + c)), row_fg);
        video.vram_write8(static_cast<std::uint32_t>((gy + r + 1) * 320 + (gx + c + 1)), 0u);
      }
    }
  }
  glyphs.on_big5_glyph_15x15(gx, gy, big5_cross, base_fg, true, 1u, 0xA000u, video);
  video.latch_frame();
  glyphs.sync_and_latch(video);
  EXPECT_TRUE(glyphs.has_active_glyphs());
  EXPECT_TRUE(glyphs.active_tile_count() > 0);

  // Overwrite VRAM with dark brown (index 42, non-zero!) -> BOTH fg AND shadow
  // must clear completely with zero ghosting!
  for (int y = gy - 2; y < gy + 18; ++y) {
    for (int x = gx - 2; x < gx + 18; ++x) {
      video.vram_write8(static_cast<std::uint32_t>(y * 320 + x), 42u);
    }
  }
  video.latch_frame();
  glyphs.sync_and_latch(video);
  EXPECT_TRUE(!glyphs.has_active_glyphs());
  EXPECT_EQ(glyphs.active_tile_count(), 0);

  // Video: off-screen mark_glyph_rect rejection + wrapped CRTC start address dirty tracking
  {
    VgaMode13Video v2;
    v2.reset_mode(0x13u, true);
    v2.mark_glyph_rect(-50, -50, 10, 10);
    v2.mark_glyph_rect(400, 300, 16, 16);
    EXPECT_EQ(v2.live_glyph_tiles()[0], 0u);
    EXPECT_EQ(v2.live_glyph_tiles()[VgaMode13Video::kTileCount - 1], 0u);

    // Set CRTC start address = 400 (byte offset 1600) so VRAM [64000..65535] is visible
    v2.port_out8(0x03D4u, 0x0Cu);
    v2.port_out8(0x03D5u, static_cast<std::uint8_t>((400u >> 8) & 0xFFu));
    v2.port_out8(0x03D4u, 0x0Du);
    v2.port_out8(0x03D5u, static_cast<std::uint8_t>(400u & 0xFFu));
    v2.latch_frame();
    std::array<std::uint8_t, VgaMode13Video::kTileCount> dt{};
    bool pal_chg = false;
    (void)v2.consume_dirty_tiles(dt, pal_chg);

    v2.vram_write8(64500u, 0x5Au);
    v2.vram_write32(64600u, 0x11223344u);
    v2.latch_frame();
    EXPECT_TRUE(v2.consume_dirty_tiles(dt, pal_chg));
    EXPECT_EQ(v2.latched_vram()[64500u - 1600u], 0x5Au);
    EXPECT_EQ(v2.latched_vram()[64600u - 1600u], 0x44u);
  }

  // ASCII 8x15 + offscreen promotion + Style 2/3 skip + palette index 255 + same-frame redraw
  {
    video.reset_mode(0x13u, true);
    glyphs.reset();
    std::array<std::uint8_t, 15> ascii_i{};
    ascii_i.fill(0x18u);
    // Paint matching VRAM for ASCII 8x15 at (10,10) with fg = 0xFF (palette index 255!)
    for (int r = 0; r < 15; ++r) {
      for (int c = 0; c < 8; ++c) {
        if ((ascii_i[static_cast<std::size_t>(r)] >> (7 - c)) & 1u) {
          video.vram_write8(static_cast<std::uint32_t>((10 + r) * 320 + (10 + c)), 0xFFu);
          video.vram_write8(static_cast<std::uint32_t>((10 + r + 1) * 320 + (10 + c + 1)), 0u);
        }
      }
    }
    glyphs.on_ascii_glyph_8x15(10, 10, ascii_i, 0xFFu, true, 0x5000u, video);
    glyphs.promote_offscreen_to_front(0x5000u, video);
    video.latch_frame();
    glyphs.sync_and_latch(video);
    EXPECT_TRUE(glyphs.has_active_glyphs());
    EXPECT_TRUE(glyphs.active_tile_count() > 0);
    glyphs.clear_offscreen(0x5000u);

    // Same-frame redraw at same location with a smaller 1-pixel bitmap replaces old fg coverage
    std::array<std::uint8_t, 15> ascii_dot{};
    ascii_dot[0] = 0x80u;
    video.vram_write8(10u * 320u + 10u, 0x0Fu);
    glyphs.on_ascii_glyph_8x15(10, 10, ascii_dot, 0x0Fu, false, 0xA000u, video);
    video.latch_frame();
    glyphs.sync_and_latch(video);
    EXPECT_TRUE(glyphs.has_active_glyphs());

    // Disabling glyph layer clears both glyph active tiles and video latched glyph tiles
    glyphs.set_enabled(false);
    glyphs.sync_and_latch(video);
    EXPECT_TRUE(!glyphs.has_active_glyphs());
    EXPECT_EQ(video.latched_glyph_tiles()[0], 0u);
    glyphs.set_enabled(true);

    // Style 2 skip must not leak dirty glyph tile marks onto video when no pre-write surface is supplied
    video.reset_mode(0x13u, true);
    glyphs.on_big5_glyph_15x15(0, 0, big5_cross, 0x0Fu, false, 2u, 0xA000u, video);
    EXPECT_EQ(video.live_glyph_tiles()[0], 0u);

    // FontScaleMode::Unscaled: crisp per-pixel glyph mask without allocating 4x HD overlay,
    // plus Style 2 darkening with surface snapshot, RLE digits, and offscreen save/restore
    {
      VgaMode13Video uv;
      uv.reset_mode(0x13u, true);
      GlyphLayer4x ugl;
      ugl.set_mode(FontScaleMode::Unscaled);
      EXPECT_TRUE(ugl.enabled());
      EXPECT_TRUE(!ugl.hd_overlay_enabled());

      // Style 0 Big5 glyph at (16,16)
      for (int r = 0; r < 15; ++r) {
        const std::uint16_t row_bits = (r == 7) ? 0xFFFEu : 0x0100u;
        for (int c = 0; c < 15; ++c) {
          if ((row_bits >> (15 - c)) & 1u) {
            uv.vram_write8(static_cast<std::uint32_t>((16 + r) * 320 + (16 + c)), 0x2Eu);
            uv.vram_write8(static_cast<std::uint32_t>((16 + r + 1) * 320 + (16 + c + 1)), 0u);
          }
        }
      }
      ugl.on_big5_glyph_15x15(16, 16, big5_cross, 0x2Eu, true, 0u, 0xA000u, uv);
      uv.latch_frame();
      ugl.sync_and_latch(uv);
      EXPECT_TRUE(ugl.has_active_glyphs());
      EXPECT_TRUE(!ugl.has_hd_overlay());
      EXPECT_TRUE(ugl.latched_argb().empty());
      EXPECT_TRUE(uv.latched_has_glyph_mask());
      // Exact stroke pixel is masked; corner background pixel in the SAME 16x16 tile is NOT masked!
      EXPECT_EQ(uv.latched_glyph_mask()[23u * 320u + 23u], 1u);
      EXPECT_EQ(uv.latched_glyph_mask()[16u * 320u + 16u], 0u);

      // Save front -> offscreen 0x6000, clear front, then restore from 0x6000
      ugl.save_front_to_offscreen(0x6000u, uv);
      ugl.promote_offscreen_to_front(0x7000u, uv);  // empty seg clears front
      ugl.sync_and_latch(uv);
      EXPECT_TRUE(!ugl.has_active_glyphs());
      EXPECT_TRUE(!uv.latched_has_glyph_mask());
      ugl.promote_offscreen_to_front(0x6000u, uv);
      ugl.sync_and_latch(uv);
      EXPECT_TRUE(ugl.has_active_glyphs());
      EXPECT_EQ(uv.latched_glyph_mask()[23u * 320u + 23u], 1u);

      // Style 2 dimmed Big5 glyph using pre-write surface snapshot
      std::array<std::uint8_t, VgaMode13Video::kVramBytes> pre_surf{};
      pre_surf.fill(0x4Cu);
      for (int y = 48; y < 64; ++y) {
        for (int x = 48; x < 64; ++x) {
          uv.vram_write8(static_cast<std::uint32_t>(y * 320 + x), 0x4Cu);
        }
      }
      ugl.on_big5_glyph_15x15(48, 48, big5_cross, 0x0Fu, false, 2u, 0xA000u, uv,
                              pre_surf.data());
      for (int r = 0; r < 15; ++r) {
        const std::uint16_t row_bits = (r == 7) ? 0xFFFEu : 0x0100u;
        for (int c = 0; c < 15; ++c) {
          if ((row_bits >> (15 - c)) & 1u) {
            uv.vram_write8(static_cast<std::uint32_t>((48 + r) * 320 + (48 + c)),
                           static_cast<std::uint8_t>((0x4Cu & 0xF0u) | ((0x4Cu & 0x0Fu) >> 1)));
          }
        }
      }
      uv.latch_frame();
      ugl.sync_and_latch(uv);
      EXPECT_EQ(uv.latched_glyph_mask()[55u * 320u + 55u], 1u);
      EXPECT_EQ(uv.latched_glyph_mask()[48u * 320u + 48u], 0u);

      // RLE digit sprite (3x3: black outline at (0,1), bright digit core at (1,1))
      const std::array<std::uint8_t, 12> rle_digit = {
          3u, 0u, 3u, 0u,      // w=3, h=3
          0x83u,               // skip row 0 (3 transparent px)
          2u, 0x00u, 0x1Eu,    // row 1: black outline + bright pixel
          0x84u,               // skip rest
          0u, 0u, 0u,
      };
      uv.vram_write8(81u * 320u + 80u, 0x00u);
      uv.vram_write8(81u * 320u + 81u, 0x1Eu);
      ugl.on_rle_glyph(80, 80, rle_digit, 0xA000u, uv);
      uv.latch_frame();
      ugl.sync_and_latch(uv);
      EXPECT_EQ(uv.latched_glyph_mask()[81u * 320u + 80u], 1u);
      EXPECT_EQ(uv.latched_glyph_mask()[81u * 320u + 81u], 1u);
      EXPECT_EQ(uv.latched_glyph_mask()[80u * 320u + 80u], 0u);
      // Overwrite digit core -> both core AND dependent black outline clear!
      uv.vram_write8(81u * 320u + 81u, 0x33u);
      uv.latch_frame();
      ugl.sync_and_latch(uv);
      EXPECT_EQ(uv.latched_glyph_mask()[81u * 320u + 80u], 0u);
      EXPECT_EQ(uv.latched_glyph_mask()[81u * 320u + 81u], 0u);
    }
  }

  // MixedAudio: OPL2 Timers + FM synthesis, Sound Blaster DSP + DMA + IRQ 7, PC Speaker, SPSC ring
  MixedAudio audio;
  std::vector<std::uint8_t> dma_ram(65536, 0x80u);
  for (int i = 0; i < 512; ++i) {
    dma_ram[0x1000 + i] = static_cast<std::uint8_t>(
        128 + static_cast<int>(100.0 * std::sin(i * 0.25)));
  }
  audio.attach_guest_ram(dma_ram.data(), dma_ram.size());
  int sb_irqs = 0;
  audio.set_sb_irq_callback([&]() { ++sb_irqs; });

  // OPL2 AdLib detection sequence (exact PAL 0x2DA9B sequence)
  auto opl_w = [&](std::uint8_t reg, std::uint8_t val) {
    audio.port_out8(0x0388u, reg);
    audio.port_out8(0x0389u, val);
  };
  opl_w(0x04u, 0x60u);
  opl_w(0x04u, 0x80u);
  EXPECT_EQ(audio.port_in8(0x0388u) & 0xE0u, 0x00u);
  opl_w(0x02u, 0xFFu);
  opl_w(0x04u, 0x21u);
  for (int i = 0; i < 100; ++i) (void)audio.port_in8(0x0388u);
  EXPECT_EQ(audio.port_in8(0x0388u) & 0xE0u, 0xC0u);
  opl_w(0x04u, 0x60u);
  opl_w(0x04u, 0x80u);

  // Key-on an audible OPL2 FM sine note on channel 0
  opl_w(0x20u, 0x01u);
  opl_w(0x40u, 0x10u);
  opl_w(0x60u, 0xF0u);
  opl_w(0x80u, 0x77u);
  opl_w(0x23u, 0x01u);
  opl_w(0x43u, 0x00u);
  opl_w(0x63u, 0xF0u);
  opl_w(0x83u, 0x77u);
  opl_w(0xA0u, 0x98u);
  opl_w(0xB0u, 0x31u);  // Key on!
  audio.advance_seconds(0.03);
  EXPECT_TRUE(audio.peak_music_sample() > 100);

  // Sound Blaster DSP reset -> 0xAA, ID 0xE0, Test reg 0xE4/0xE8, Version 0xE1
  audio.port_out8(0x0226u, 1u);
  audio.port_out8(0x0226u, 0u);
  EXPECT_EQ(audio.port_in8(0x022Eu) & 0x80u, 0x80u);
  EXPECT_EQ(audio.port_in8(0x022Au), 0xAAu);

  audio.port_out8(0x022Cu, 0xE0u);
  audio.port_out8(0x022Cu, 0x5Au);
  EXPECT_EQ(audio.port_in8(0x022Au), static_cast<std::uint8_t>(~0x5Au));

  audio.port_out8(0x022Cu, 0xE4u);
  audio.port_out8(0x022Cu, 0xC3u);
  audio.port_out8(0x022Cu, 0xE8u);
  EXPECT_EQ(audio.port_in8(0x022Au), 0xC3u);

  audio.port_out8(0x022Cu, 0xE1u);
  EXPECT_EQ(audio.port_in8(0x022Au), 0x02u);
  EXPECT_EQ(audio.port_in8(0x022Au), 0x01u);

  // Speaker On + 8237 DMA1 + single-cycle 8-bit DMA transfer -> audible SFX + IRQ 7
  audio.port_out8(0x022Cu, 0xD1u);
  audio.port_out8(0x022Cu, 0xD8u);
  EXPECT_EQ(audio.port_in8(0x022Au), 0xFFu);
  audio.port_out8(0x000Au, 0x05u);  // Mask ch1
  audio.port_out8(0x000Cu, 0x00u);  // Clear flipflop
  audio.port_out8(0x000Bu, 0x49u);  // Single-cycle read ch1
  audio.port_out8(0x0002u, 0x00u);  // Addr lo
  audio.port_out8(0x0002u, 0x10u);  // Addr hi = 0x1000
  audio.port_out8(0x0083u, 0x00u);  // Page 0
  audio.port_out8(0x0003u, 0xFFu);  // Count lo = 255 (256 bytes)
  audio.port_out8(0x0003u, 0x00u);  // Count hi
  audio.port_out8(0x000Au, 0x01u);  // Unmask ch1
  audio.port_out8(0x022Cu, 0x40u);
  audio.port_out8(0x022Cu, 0xA6u);  // ~11025 Hz
  audio.port_out8(0x022Cu, 0x14u);
  audio.port_out8(0x022Cu, 0xFFu);
  audio.port_out8(0x022Cu, 0x00u);
  EXPECT_TRUE(audio.sb_dma_active());
  const std::uint16_t before_cnt = audio.dma_ch1_remaining();
  audio.advance_seconds(0.04);
  EXPECT_TRUE(sb_irqs >= 1);
  EXPECT_TRUE(audio.peak_sfx_sample() > 100);
  EXPECT_TRUE(audio.dma_ch1_remaining() != before_cnt);

  // Volume muting, output_enabled/drain_consumer hotplug contract, NaN/inf DMA guard,
  // single-cycle DMA TC masking, and concurrent SPSC ring TSan stress test
  audio.reset_peak_samples();
  audio.set_music_volume(0);
  audio.set_sfx_volume(0);
  audio.advance_seconds(0.02);
  EXPECT_EQ(audio.peak_music_sample(), 0);
  EXPECT_EQ(audio.peak_sfx_sample(), 0);
  audio.set_music_volume(100);
  audio.set_sfx_volume(100);
  std::vector<std::int16_t> pcm(2048);
  const std::uint32_t got = audio.pull_stereo_s16(pcm.data(), 1024);
  EXPECT_TRUE(got > 0u);

  // step_sb_dma_us non-finite / negative / huge clamps
  audio.step_sb_dma_us(std::numeric_limits<double>::quiet_NaN());
  audio.step_sb_dma_us(std::numeric_limits<double>::infinity());
  audio.step_sb_dma_us(-50.0);
  audio.step_sb_dma_us(1e9);

  // Single-cycle DMA TC masks ch1 (port 0x08 status bit 1 set, remaining frozen after TC)
  const std::uint16_t post_tc_rem = audio.dma_ch1_remaining();
  audio.advance_seconds(0.01);
  EXPECT_EQ(audio.dma_ch1_remaining(), post_tc_rem);

  // Output disabled keeps advancing OPL2/SB state without buffering; drain_consumer clears ring
  audio.drain_consumer();
  EXPECT_EQ(audio.buffered_frames(), 0u);
  audio.set_output_enabled(false);
  EXPECT_TRUE(!audio.output_enabled());
  const std::uint64_t frames_before = audio.total_rendered_frames();
  audio.advance_seconds(0.05);
  EXPECT_TRUE(audio.total_rendered_frames() > frames_before);
  EXPECT_EQ(audio.buffered_frames(), 0u);
  audio.set_output_enabled(true);
  EXPECT_TRUE(audio.output_enabled());

  // Concurrent SPSC producer/consumer stress test (>10 ring wraparounds under TSan)
  {
    std::atomic<bool> stop_consumer{false};
    std::atomic<std::uint64_t> pulled_frames{0};
    std::thread consumer([&]() {
      std::array<std::int16_t, 512> buf{};
      while (!stop_consumer.load(std::memory_order_acquire)) {
        pulled_frames.fetch_add(audio.pull_stereo_s16(buf.data(), 256u),
                                std::memory_order_relaxed);
        std::this_thread::yield();
      }
      pulled_frames.fetch_add(audio.pull_stereo_s16(buf.data(), 256u),
                              std::memory_order_relaxed);
    });
    for (int iter = 0; iter < 200; ++iter) {
      if (iter == 50) audio.set_output_enabled(false);
      if (iter == 70) audio.set_output_enabled(true);
      audio.advance_seconds(0.01);  // ~441 frames/iter -> ~88k frames total
    }
    stop_consumer.store(true, std::memory_order_release);
    consumer.join();
    EXPECT_TRUE(pulled_frames.load() > 0u);
    audio.drain_consumer();
    EXPECT_EQ(audio.buffered_frames(), 0u);
  }
}

// ============================================================================
// 5. DosKernel & X86Machine synthetic x86 execution
// ============================================================================
void test_dos_and_machine() {
  using namespace pal;

  TempDir td("pal_dos");
  const auto game_dir = td.path / "game";
  const auto save_dir = td.path / "save";
  std::filesystem::create_directories(game_dir);
  std::filesystem::create_directories(save_dir);
  write_bytes(game_dir / "HELLO.TXT", {'H', 'I', '!', '\n'});

  MachineConfig cfg;
  cfg.game_dir = game_dir;
  cfg.save_dir = save_dir;
  cfg.deterministic = true;
  X86Machine m(cfg);

  // MCB First/Best/Last fit, resize, coalesce
  auto b1 = m.dos().mcb_alloc(0x100u, 0x1000u);
  auto b2 = m.dos().mcb_alloc(0x200u, 0x1000u);
  EXPECT_TRUE(b1.has_value() && b2.has_value());
  EXPECT_TRUE(m.dos().mcb_free(*b1));
  EXPECT_TRUE(m.dos().mcb_resize(*b2, 0x300u));
  EXPECT_TRUE(m.dos().mcb_free(*b2));

  // Synthetic x86 program testing:
  //   INT 11h (must == 0x0024 NO FPU!), INT 12h (== 640),
  //   INT 2Fh AX=1500h (MSCDEX BX == 0), INT 2Fh AX=4300h (XMS AL == 0x80),
  //   INT 10h AX=0013h + rep stosd Mode 13h VRAM,
  //   INT 21h AH=4Ch exit code 0x2A.
  const std::vector<std::uint8_t> code = {
      0xCD, 0x11,              // int 11h -> AX = 0x0024
      0x89, 0xC3,              // mov bx, ax
      0xCD, 0x12,              // int 12h -> AX = 640
      0x89, 0xC1,              // mov cx, ax
      0xB8, 0x00, 0x15,        // mov ax, 1500h
      0xBB, 0x99, 0x00,        // mov bx, 99h
      0xCD, 0x2F,              // int 2Fh -> BX = 0 (no CD-ROM)
      0x89, 0xDA,              // mov dx, bx (0)
      0xB8, 0x00, 0x43,        // mov ax, 4300h
      0xCD, 0x2F,              // int 2Fh -> AL = 0x80 (XMS)
      0x88, 0xC6,              // mov dh, al (0x80)
      0xB8, 0x13, 0x00,        // mov ax, 0013h
      0xCD, 0x10,              // int 10h
      0xB8, 0x00, 0xA0,        // mov ax, 0xA000
      0x8E, 0xC0,              // mov es, ax
      0x31, 0xFF,              // xor di, di
      0x66, 0xB8, 0x11, 0x22, 0x33, 0x44,  // mov eax, 0x44332211
      0x66, 0xAB,              // stosd
      0xB8, 0x2A, 0x4C,        // mov ax, 4C2Ah
      0xCD, 0x21,              // int 21h (exit 0x2A)
  };
  m.load_synthetic_code(0x2000u, 0x0100u, code);
  m.step_instructions(200);
  EXPECT_TRUE(m.exited());
  EXPECT_EQ(m.exit_code(), 0x2Au);
  EXPECT_EQ(m.emu()->x86.R_CX, 640u);
  EXPECT_EQ(m.emu()->x86.R_DL, 0u);
  EXPECT_EQ(m.emu()->x86.R_DH, 0x80u);
  EXPECT_EQ(m.video().vram_read32(0), 0x44332211u);

  // Verify INT 11h specifically via standalone check
  X86Machine m2(cfg);
  const std::vector<std::uint8_t> int11_code = {
      0xCD, 0x11,        // int 11h
      0x89, 0xC3,        // mov bx, ax
      0xB8, 0x00, 0x4C,  // mov ax, 4C00h
      0xCD, 0x21,
  };
  m2.load_synthetic_code(0x2000u, 0x0100u, int11_code);
  m2.step_instructions(50);
  EXPECT_EQ(m2.emu()->x86.R_BX, 0x0024u);

  // Boot a synthetic COM executable that creates, writes, seeks, reads, and
  // closes a file in save_dir via INT 21h!
  std::vector<std::uint8_t> com_prog = {
      // Create "OUT.RPG": AH=3Ch, CX=0, DX=0x0130
      0xB4, 0x3C, 0x31, 0xC9, 0xBA, 0x30, 0x01, 0xCD, 0x21,
      0x89, 0xC3,  // mov bx, ax (handle)
      // Write 4 bytes from DX=0x0138: AH=40h, CX=4
      0xB4, 0x40, 0xB9, 0x04, 0x00, 0xBA, 0x38, 0x01, 0xCD, 0x21,
      // Close handle: AH=3Eh
      0xB4, 0x3E, 0xCD, 0x21,
      // Exit 0
      0xB8, 0x00, 0x4C, 0xCD, 0x21,
  };
  com_prog.resize(0x40, 0);
  std::memcpy(com_prog.data() + 0x30, "OUT.RPG", 8);
  std::memcpy(com_prog.data() + 0x38, "PAL!", 4);
  write_bytes(game_dir / "TEST.COM", com_prog);

  X86Machine m3(cfg);
  EXPECT_TRUE(m3.boot("TEST.COM"));
  for (int i = 0; i < 10 && !m3.exited(); ++i) {
    m3.run_frame(1.0 / 60.0, 0.01);
  }
  EXPECT_TRUE(m3.exited());
  EXPECT_EQ(m3.exit_code(), 0u);
  EXPECT_TRUE(std::filesystem::exists(save_dir / "OUT.RPG"));
  EXPECT_TRUE(!std::filesystem::exists(game_dir / "OUT.RPG"));

  // Speed multiplier cycling + IRQ0/IRQ1 delivery
  EXPECT_EQ(m3.base_speed_multiplier(), 1);
  EXPECT_EQ(m3.cycle_base_speed_multiplier(), 2);
  EXPECT_EQ(m3.cycle_base_speed_multiplier(), 4);
  EXPECT_EQ(m3.cycle_base_speed_multiplier(), 1);
  m3.set_turbo_held(true);
  EXPECT_EQ(m3.effective_speed_multiplier(), 16);
  m3.set_turbo_held(false);
}

// ============================================================================
// 6. CheatEngine: all presets, individual flags, DATA.MKF 1-HP, Shift noclip
// ============================================================================
void test_cheats() {
  using namespace pal;

  // Presets
  CheatConfig c_story, c_god, c_rich, c_all, c_bad;
  EXPECT_TRUE(c_story.apply_preset("story"));
  EXPECT_TRUE(c_story.god_mode && c_story.no_encounters && c_story.inf_cash);
  EXPECT_TRUE(c_god.apply_preset("god"));
  EXPECT_TRUE(c_god.god_mode && c_god.one_hit_kill && c_god.max_stats && c_god.all_spells);
  EXPECT_TRUE(c_rich.apply_preset("rich"));
  EXPECT_TRUE(c_rich.inf_cash && c_rich.all_items && c_rich.inf_items);
  EXPECT_TRUE(c_all.apply_preset("all"));
  EXPECT_TRUE(c_all.noclip && c_all.travel && c_all.travel_enabled() &&
              c_all.xp_mult >= 5 && c_all.gold_mult >= 5);
  EXPECT_TRUE(!c_story.travel && !c_story.travel_enabled());
  EXPECT_TRUE(!c_god.travel && !c_god.travel_enabled());
  EXPECT_TRUE(!c_rich.travel && !c_rich.travel_enabled());
  EXPECT_TRUE(!c_bad.apply_preset("unknown"));

  // Travel-only and initial_warp-only CheatConfigs must not require data anchors.
  {
    CheatConfig c_travel_only;
    c_travel_only.travel = true;
    EXPECT_TRUE(c_travel_only.travel_enabled());
    EXPECT_TRUE(c_travel_only.any_enabled());
    EXPECT_TRUE(!c_travel_only.needs_data_anchors());

    CheatConfig c_warp_only;
    WarpRequest wr{};
    wr.scene_id = 23u;
    c_warp_only.initial_warp = wr;
    EXPECT_TRUE(c_warp_only.travel_enabled());
    EXPECT_TRUE(c_warp_only.any_enabled());
    EXPECT_TRUE(!c_warp_only.needs_data_anchors());
  }

  // Build synthetic guest RAM with contiguous SAVEDGAME + PAL obstacle routine
  std::vector<std::uint8_t> ram(0xA0000u, 0u);
  constexpr std::uint32_t kSaveBase = 0x30000u;
  constexpr std::uint32_t kRolesLin = kSaveBase + CheatEngine::kSaveOffPlayerRoles;
  write_le16(ram.data() + kSaveBase + CheatEngine::kSaveOffChaseRange, 3u);
  write_le32(ram.data() + kSaveBase + CheatEngine::kSaveOffCash, 500u);
  // 6 hero name IDs `{36, 37, 38, 40, 39, 41}` at PlayerRoles + 3*12
  for (int i = 0; i < 6; ++i) {
    write_le16(ram.data() + kRolesLin + 3u * 12u + i * 2, CheatEngine::kHeroNameIds[static_cast<std::size_t>(i)]);
    write_le16(ram.data() + kRolesLin + 6u * 12u + i * 2, 10u);   // Lv
    write_le16(ram.data() + kRolesLin + 7u * 12u + i * 2, 200u);  // MaxHP
    write_le16(ram.data() + kRolesLin + 8u * 12u + i * 2, 100u);  // MaxMP
    write_le16(ram.data() + kRolesLin + 9u * 12u + i * 2, 50u);   // HP
    write_le16(ram.data() + kRolesLin + 10u * 12u + i * 2, 10u);  // MP
  }
  // Poison byte
  ram[kSaveBase + CheatEngine::kSaveOffPoison] = 0x05u;
  // Place verified PAL obstacle check signature at 0x28000
  constexpr std::uint32_t kObsLin = 0x28000u;
  static constexpr std::uint8_t kObsSig[11] = {
      0x25, 0x00, 0x20, 0x74, 0x03, 0xB8, 0xFF, 0xFF, 0x35, 0xFF, 0xFF};
  std::memcpy(ram.data() + kObsLin, kObsSig, sizeof(kObsSig));

  XmsManager xms;
  Keyboard8042 kbd;

  // Test `all` preset
  CheatEngine eng(c_all);
  eng.tick(ram.data(), ram.size(), xms, kbd, 0x0400u);
  EXPECT_TRUE(eng.anchored());
  EXPECT_TRUE(eng.noclip_anchored());
  EXPECT_EQ(eng.noclip_site_addr(), kObsLin);
  EXPECT_EQ(read_le16(ram.data() + kRolesLin + 6u * 12u), 99u);    // Lv99
  EXPECT_EQ(read_le16(ram.data() + kRolesLin + 9u * 12u), 999u);   // HP999
  EXPECT_EQ(read_le16(ram.data() + kRolesLin + 10u * 12u), 999u);  // MP999
  EXPECT_EQ(read_le32(ram.data() + kSaveBase + CheatEngine::kSaveOffCash), 9999999u);
  EXPECT_EQ(read_le16(ram.data() + kSaveBase + CheatEngine::kSaveOffChaseRange), 0u);
  EXPECT_EQ(ram[kSaveBase + CheatEngine::kSaveOffPoison], 0u);
  EXPECT_EQ(read_le16(ram.data() + kSaveBase + CheatEngine::kSaveOffInventory + 2u), 99u);
  EXPECT_TRUE(read_le16(ram.data() + kRolesLin + 31u * 12u) != 0u);  // Spell unlocked

  // Shift-gated --cheat-noclip: MUST remain unpatched when Shift is NOT held!
  EXPECT_EQ(ram[kObsLin + 0], 0x25u);
  EXPECT_EQ(ram[kObsLin + 1], 0x00u);
  EXPECT_EQ(ram[kObsLin + 2], 0x20u);

  // Hold Left Shift -> patched to `xor ax, ax; nop` (`31 C0 90`)
  kbd.push_scancode(0x2Au, true);
  eng.tick(ram.data(), ram.size(), xms, kbd, 0x0400u);
  EXPECT_EQ(ram[kObsLin + 0], 0x31u);
  EXPECT_EQ(ram[kObsLin + 1], 0xC0u);
  EXPECT_EQ(ram[kObsLin + 2], 0x90u);

  // Release Left Shift -> immediately restored to `25 00 20`!
  kbd.push_scancode(0x2Au, false);
  eng.tick(ram.data(), ram.size(), xms, kbd, 0x0400u);
  EXPECT_EQ(ram[kObsLin + 0], 0x25u);
  EXPECT_EQ(ram[kObsLin + 1], 0x00u);
  EXPECT_EQ(ram[kObsLin + 2], 0x20u);

  // Noclip restore regressions: sync_noclip on focus-loss (release_all_keys),
  // config disable while patched, and reset(ram, size) while patched!
  kbd.push_scancode(0x2Au, true);
  eng.sync_noclip(ram.data(), ram.size(), kbd);
  EXPECT_EQ(ram[kObsLin + 0], 0x31u);
  kbd.release_all_keys();
  eng.sync_noclip(ram.data(), ram.size(), kbd);
  EXPECT_EQ(ram[kObsLin + 0], 0x25u);
  EXPECT_EQ(ram[kObsLin + 1], 0x00u);
  EXPECT_EQ(ram[kObsLin + 2], 0x20u);

  kbd.push_scancode(0x2Au, true);
  eng.sync_noclip(ram.data(), ram.size(), kbd);
  EXPECT_EQ(ram[kObsLin + 0], 0x31u);
  {
    CheatConfig c_off;
    eng.set_config(c_off);
    eng.sync_noclip(ram.data(), ram.size(), kbd);
    EXPECT_EQ(ram[kObsLin + 0], 0x25u);
    EXPECT_EQ(ram[kObsLin + 1], 0x00u);
    EXPECT_EQ(ram[kObsLin + 2], 0x20u);
  }
  eng.set_config(c_all);
  eng.sync_noclip(ram.data(), ram.size(), kbd);
  EXPECT_EQ(ram[kObsLin + 0], 0x31u);
  eng.reset(ram.data(), ram.size());
  EXPECT_EQ(ram[kObsLin + 0], 0x25u);
  EXPECT_EQ(ram[kObsLin + 1], 0x00u);
  EXPECT_EQ(ram[kObsLin + 2], 0x20u);
  kbd.release_all_keys();
  eng.tick(ram.data(), ram.size(), xms, kbd, 0x0400u);
  EXPECT_TRUE(eng.anchored());

  // .RPG save-menu preview read (cash chunk without PlayerRoles) must NOT poison live cash anchor
  const std::uint32_t live_cash_addr = eng.cash_addr();
  EXPECT_TRUE(live_cash_addr != 0u);
  eng.on_file_io("2.RPG", false, CheatEngine::kSaveOffCash, 0x60000u, 0x100u,
                 ram.data(), ram.size());
  EXPECT_EQ(eng.cash_addr(), live_cash_addr);

  // DATA.MKF write ignored & boundary HPs (0, 1, 60000) untouched; valid boss HP -> 1
  constexpr std::uint32_t kEnemyBuf = 0x50000u;
  write_le16(ram.data() + kEnemyBuf + 0u * 70u + 0x16u, 0u);
  write_le16(ram.data() + kEnemyBuf + 1u * 70u + 0x16u, 1750u);  // Boss HP
  write_le16(ram.data() + kEnemyBuf + 2u * 70u + 0x16u, 60000u);
  eng.on_file_io("DATA.MKF", true, 0x01BAu, kEnemyBuf, 0x2A1Cu, ram.data(), ram.size());
  EXPECT_EQ(read_le16(ram.data() + kEnemyBuf + 1u * 70u + 0x16u), 1750u);
  eng.on_file_io("DATA.MKF", false, 0x01BAu, kEnemyBuf, 0x2A1Cu, ram.data(), ram.size());
  EXPECT_EQ(read_le16(ram.data() + kEnemyBuf + 0u * 70u + 0x16u), 0u);
  EXPECT_EQ(read_le16(ram.data() + kEnemyBuf + 1u * 70u + 0x16u), 1u);
  EXPECT_EQ(read_le16(ram.data() + kEnemyBuf + 2u * 70u + 0x16u), 60000u);

  // Test EXP and Gold delta multipliers + spike guards + start_cash
  CheatConfig c_mult;
  c_mult.start_cash = 12345u;
  c_mult.gold_mult = 10;
  c_mult.xp_mult = 5;
  CheatEngine eng2(c_mult);
  write_le16(ram.data() + kSaveBase + CheatEngine::kSaveOffExp, 100u);
  eng2.tick(ram.data(), ram.size(), xms, kbd, 0x0400u);
  EXPECT_EQ(read_le32(ram.data() + kSaveBase + CheatEngine::kSaveOffCash), 12345u);
  // Simulate gaining +50 gold and +20 EXP
  write_le32(ram.data() + kSaveBase + CheatEngine::kSaveOffCash, 12345u + 50u);
  write_le16(ram.data() + kSaveBase + CheatEngine::kSaveOffExp, 100u + 20u);
  eng2.tick(ram.data(), ram.size(), xms, kbd, 0x0400u);
  EXPECT_EQ(read_le32(ram.data() + kSaveBase + CheatEngine::kSaveOffCash), 12345u + 500u);
  EXPECT_EQ(read_le16(ram.data() + kSaveBase + CheatEngine::kSaveOffExp), 100u + 100u);
  // Spike guards (>= 500000 gold delta, >= 20000 EXP delta) must NOT be multiplied
  write_le32(ram.data() + kSaveBase + CheatEngine::kSaveOffCash, 12345u + 500u + 600000u);
  write_le32(ram.data() + kSaveBase + CheatEngine::kSaveOffExp, 100u + 100u + 25000u);
  eng2.tick(ram.data(), ram.size(), xms, kbd, 0x0400u);
  EXPECT_EQ(read_le32(ram.data() + kSaveBase + CheatEngine::kSaveOffCash), 12345u + 500u + 600000u);
  EXPECT_EQ(read_le32(ram.data() + kSaveBase + CheatEngine::kSaveOffExp), 100u + 100u + 25000u);
  // 32-bit dwExp (> 65535) must not truncate to 16-bit or cap at 65000
  write_le32(ram.data() + kSaveBase + CheatEngine::kSaveOffExp, 70000u);
  eng2.tick(ram.data(), ram.size(), xms, kbd, 0x0400u);  // spike guard -> baseline 70000
  EXPECT_EQ(read_le32(ram.data() + kSaveBase + CheatEngine::kSaveOffExp), 70000u);
  write_le32(ram.data() + kSaveBase + CheatEngine::kSaveOffExp, 70000u + 500u);
  eng2.tick(ram.data(), ram.size(), xms, kbd, 0x0400u);
  EXPECT_EQ(read_le32(ram.data() + kSaveBase + CheatEngine::kSaveOffExp), 70000u + 2500u);
  // When PAL_AwardBattleExp hook is active, polling EXP multiplier must skip
  // to avoid double-multiplying battle EXP.
  eng2.set_battle_exp_hooked(true);
  EXPECT_TRUE(eng2.battle_exp_hooked());
  write_le32(ram.data() + kSaveBase + CheatEngine::kSaveOffExp, 72500u + 100u);
  eng2.tick(ram.data(), ram.size(), xms, kbd, 0x0400u);
  EXPECT_EQ(read_le32(ram.data() + kSaveBase + CheatEngine::kSaveOffExp), 72600u);
  eng2.set_battle_exp_hooked(false);

  // Sibling anchor invalidation when PlayerRoles signature disappears (re-validated every 60 frames)
  write_le16(ram.data() + kRolesLin + 3u * 12u, 0xFFFFu);
  for (int f = 0; f < 60; ++f) {
    eng.tick(ram.data(), ram.size(), xms, kbd, 0x0400u);
  }
  EXPECT_TRUE(!eng.anchored());
  EXPECT_EQ(eng.cash_addr(), 0u);
  EXPECT_EQ(eng.inventory_addr(), 0u);
  // Decoy hero-name-ID vector with lv0 == 0 must be rejected
  write_le16(ram.data() + kRolesLin + 3u * 12u, CheatEngine::kHeroNameIds[0]);
  write_le16(ram.data() + kRolesLin + 6u * 12u, 0u);
  for (int f = 0; f < 65; ++f) {
    eng.tick(ram.data(), ram.size(), xms, kbd, 0x0400u);
  }
  EXPECT_TRUE(!eng.anchored());
}

// ============================================================================
// 7. Upscaler, RenderPolicy, FrameMailbox, GpuFrameMailbox, PresentTracker,
//    GlLoader, GlRenderer (mock + live OpenGL 3.3 GPU vs CPU pixel-exact parity)
// ============================================================================
struct MockGlState {
  int compile_ok = 1;
  int link_ok = 1;
  int fail_compile_on_call = 0;  // 1-based shader compile failure trigger (0=disabled)
  int fail_link_on_call = 0;     // 1-based program link failure trigger (0=disabled)
  int compile_calls = 0;
  int link_calls = 0;
  pal::gpu::GLenum gl_err = 0;
  pal::gpu::GLenum fail_read_err = 0;
  pal::gpu::GLenum fbo_status = pal::gpu::kGlFramebufferComplete;
  pal::gpu::GLuint next_id = 1;
  int draw_calls = 0;
  int scissor_calls = 0;
  int tex_sub_calls = 0;
  int read_pixels_calls = 0;
  std::unordered_set<pal::gpu::GLuint> live_objects;
};
MockGlState* g_mock_gl = nullptr;

const pal::gpu::GLubyte* PAL_GL_APIENTRY mock_get_string(pal::gpu::GLenum) {
  return reinterpret_cast<const pal::gpu::GLubyte*>("3.3.0 MockGL");
}
void PAL_GL_APIENTRY mock_get_integerv(pal::gpu::GLenum pname, pal::gpu::GLint* d) {
  if (pname == pal::gpu::kGlMaxTextureSize) *d = 4096;
  else *d = 3;
}
pal::gpu::GLenum PAL_GL_APIENTRY mock_get_error() {
  if (!g_mock_gl) return 0;
  const pal::gpu::GLenum err = g_mock_gl->gl_err;
  g_mock_gl->gl_err = 0;
  return err;
}
void PAL_GL_APIENTRY mock_noop_e(pal::gpu::GLenum) {}
void PAL_GL_APIENTRY mock_viewport(pal::gpu::GLint, pal::gpu::GLint, pal::gpu::GLsizei, pal::gpu::GLsizei) {}
void PAL_GL_APIENTRY mock_scissor(pal::gpu::GLint, pal::gpu::GLint, pal::gpu::GLsizei, pal::gpu::GLsizei) {
  if (g_mock_gl) ++g_mock_gl->scissor_calls;
}
void PAL_GL_APIENTRY mock_clear_color(pal::gpu::GLfloat, pal::gpu::GLfloat, pal::gpu::GLfloat, pal::gpu::GLfloat) {}
void PAL_GL_APIENTRY mock_clear(pal::gpu::GLbitfield) {}
void PAL_GL_APIENTRY mock_pixel_store(pal::gpu::GLenum, pal::gpu::GLint) {}
void PAL_GL_APIENTRY mock_gen(pal::gpu::GLsizei n, pal::gpu::GLuint* ids) {
  for (pal::gpu::GLsizei i = 0; i < n; ++i) {
    const pal::gpu::GLuint id = g_mock_gl ? g_mock_gl->next_id++ : 1u;
    ids[i] = id;
    if (g_mock_gl) g_mock_gl->live_objects.insert(id);
  }
}
void PAL_GL_APIENTRY mock_del(pal::gpu::GLsizei n, const pal::gpu::GLuint* ids) {
  if (!g_mock_gl || !ids) return;
  for (pal::gpu::GLsizei i = 0; i < n; ++i) {
    if (ids[i] != 0u) g_mock_gl->live_objects.erase(ids[i]);
  }
}
void PAL_GL_APIENTRY mock_bind2(pal::gpu::GLenum, pal::gpu::GLuint) {}
void PAL_GL_APIENTRY mock_tex_param(pal::gpu::GLenum, pal::gpu::GLenum, pal::gpu::GLint) {}
void PAL_GL_APIENTRY mock_tex_image(pal::gpu::GLenum, pal::gpu::GLint, pal::gpu::GLint,
                                    pal::gpu::GLsizei, pal::gpu::GLsizei, pal::gpu::GLint,
                                    pal::gpu::GLenum, pal::gpu::GLenum, const void*) {}
void PAL_GL_APIENTRY mock_tex_sub(pal::gpu::GLenum, pal::gpu::GLint, pal::gpu::GLint,
                                  pal::gpu::GLint, pal::gpu::GLsizei, pal::gpu::GLsizei,
                                  pal::gpu::GLenum, pal::gpu::GLenum, const void*) {
  if (g_mock_gl) ++g_mock_gl->tex_sub_calls;
}
void PAL_GL_APIENTRY mock_fb_tex(pal::gpu::GLenum, pal::gpu::GLenum, pal::gpu::GLenum,
                                 pal::gpu::GLuint, pal::gpu::GLint) {}
pal::gpu::GLenum PAL_GL_APIENTRY mock_check_fb(pal::gpu::GLenum) {
  return g_mock_gl ? g_mock_gl->fbo_status : pal::gpu::kGlFramebufferComplete;
}
void PAL_GL_APIENTRY mock_read_pixels(pal::gpu::GLint, pal::gpu::GLint, pal::gpu::GLsizei w,
                                      pal::gpu::GLsizei h, pal::gpu::GLenum, pal::gpu::GLenum,
                                      void* data) {
  if (g_mock_gl) {
    ++g_mock_gl->read_pixels_calls;
    if (g_mock_gl->fail_read_err != 0u) {
      g_mock_gl->gl_err = g_mock_gl->fail_read_err;
    }
  }
  std::memset(data, 0x55, static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
}
void PAL_GL_APIENTRY mock_bind1(pal::gpu::GLuint) {}
void PAL_GL_APIENTRY mock_del_single(pal::gpu::GLuint id) {
  if (g_mock_gl && id != 0u) g_mock_gl->live_objects.erase(id);
}
void PAL_GL_APIENTRY mock_draw(pal::gpu::GLenum, pal::gpu::GLint, pal::gpu::GLsizei) {
  if (g_mock_gl) ++g_mock_gl->draw_calls;
}
pal::gpu::GLuint PAL_GL_APIENTRY mock_create_shader(pal::gpu::GLenum) {
  const pal::gpu::GLuint id = g_mock_gl ? g_mock_gl->next_id++ : 1u;
  if (g_mock_gl) g_mock_gl->live_objects.insert(id);
  return id;
}
void PAL_GL_APIENTRY mock_shader_src(pal::gpu::GLuint, pal::gpu::GLsizei,
                                     const pal::gpu::GLchar* const*, const pal::gpu::GLint*) {}
void PAL_GL_APIENTRY mock_get_shader_iv(pal::gpu::GLuint, pal::gpu::GLenum pname, pal::gpu::GLint* p) {
  if (pname == pal::gpu::kGlCompileStatus) {
    if (!g_mock_gl) { *p = 1; return; }
    ++g_mock_gl->compile_calls;
    *p = (g_mock_gl->compile_ok &&
          (g_mock_gl->fail_compile_on_call == 0 ||
           g_mock_gl->compile_calls != g_mock_gl->fail_compile_on_call))
             ? 1
             : 0;
  } else {
    *p = 12;
  }
}
void PAL_GL_APIENTRY mock_get_log(pal::gpu::GLuint, pal::gpu::GLsizei max_len,
                                  pal::gpu::GLsizei* len, pal::gpu::GLchar* buf) {
  const char* msg = "mock error";
  if (max_len > 0) std::snprintf(buf, static_cast<std::size_t>(max_len), "%s", msg);
  if (len) *len = 10;
}
pal::gpu::GLuint PAL_GL_APIENTRY mock_create_prog() {
  const pal::gpu::GLuint id = g_mock_gl ? g_mock_gl->next_id++ : 1u;
  if (g_mock_gl) g_mock_gl->live_objects.insert(id);
  return id;
}
void PAL_GL_APIENTRY mock_attach(pal::gpu::GLuint, pal::gpu::GLuint) {}
void PAL_GL_APIENTRY mock_get_prog_iv(pal::gpu::GLuint, pal::gpu::GLenum pname, pal::gpu::GLint* p) {
  if (pname == pal::gpu::kGlLinkStatus) {
    if (!g_mock_gl) { *p = 1; return; }
    ++g_mock_gl->link_calls;
    *p = (g_mock_gl->link_ok &&
          (g_mock_gl->fail_link_on_call == 0 ||
           g_mock_gl->link_calls != g_mock_gl->fail_link_on_call))
             ? 1
             : 0;
  } else {
    *p = 12;
  }
}
pal::gpu::GLint PAL_GL_APIENTRY mock_get_uni(pal::gpu::GLuint, const pal::gpu::GLchar*) { return 1; }
void PAL_GL_APIENTRY mock_u1i(pal::gpu::GLint, pal::gpu::GLint) {}
void PAL_GL_APIENTRY mock_u2i(pal::gpu::GLint, pal::gpu::GLint, pal::gpu::GLint) {}

void* mock_gl_get_proc(const char* name) {
  const std::string_view sv(name);
  if (sv == "glGetString") return reinterpret_cast<void*>(&mock_get_string);
  if (sv == "glGetIntegerv") return reinterpret_cast<void*>(&mock_get_integerv);
  if (sv == "glGetError") return reinterpret_cast<void*>(&mock_get_error);
  if (sv == "glEnable" || sv == "glDisable" || sv == "glActiveTexture") return reinterpret_cast<void*>(&mock_noop_e);
  if (sv == "glViewport") return reinterpret_cast<void*>(&mock_viewport);
  if (sv == "glScissor") return reinterpret_cast<void*>(&mock_scissor);
  if (sv == "glClearColor") return reinterpret_cast<void*>(&mock_clear_color);
  if (sv == "glClear") return reinterpret_cast<void*>(&mock_clear);
  if (sv == "glPixelStorei") return reinterpret_cast<void*>(&mock_pixel_store);
  if (sv == "glGenTextures" || sv == "glGenFramebuffers" || sv == "glGenVertexArrays") return reinterpret_cast<void*>(&mock_gen);
  if (sv == "glDeleteTextures" || sv == "glDeleteFramebuffers" || sv == "glDeleteVertexArrays") return reinterpret_cast<void*>(&mock_del);
  if (sv == "glBindTexture" || sv == "glBindFramebuffer") return reinterpret_cast<void*>(&mock_bind2);
  if (sv == "glTexParameteri") return reinterpret_cast<void*>(&mock_tex_param);
  if (sv == "glTexImage2D") return reinterpret_cast<void*>(&mock_tex_image);
  if (sv == "glTexSubImage2D") return reinterpret_cast<void*>(&mock_tex_sub);
  if (sv == "glFramebufferTexture2D") return reinterpret_cast<void*>(&mock_fb_tex);
  if (sv == "glCheckFramebufferStatus") return reinterpret_cast<void*>(&mock_check_fb);
  if (sv == "glReadPixels") return reinterpret_cast<void*>(&mock_read_pixels);
  if (sv == "glDeleteShader" || sv == "glDeleteProgram") return reinterpret_cast<void*>(&mock_del_single);
  if (sv == "glBindVertexArray" || sv == "glCompileShader" ||
      sv == "glLinkProgram" || sv == "glUseProgram") return reinterpret_cast<void*>(&mock_bind1);
  if (sv == "glDrawArrays") return reinterpret_cast<void*>(&mock_draw);
  if (sv == "glCreateShader") return reinterpret_cast<void*>(&mock_create_shader);
  if (sv == "glShaderSource") return reinterpret_cast<void*>(&mock_shader_src);
  if (sv == "glGetShaderiv") return reinterpret_cast<void*>(&mock_get_shader_iv);
  if (sv == "glGetShaderInfoLog" || sv == "glGetProgramInfoLog") return reinterpret_cast<void*>(&mock_get_log);
  if (sv == "glCreateProgram") return reinterpret_cast<void*>(&mock_create_prog);
  if (sv == "glAttachShader") return reinterpret_cast<void*>(&mock_attach);
  if (sv == "glGetProgramiv") return reinterpret_cast<void*>(&mock_get_prog_iv);
  if (sv == "glGetUniformLocation") return reinterpret_cast<void*>(&mock_get_uni);
  if (sv == "glUniform1i") return reinterpret_cast<void*>(&mock_u1i);
  if (sv == "glUniform2i") return reinterpret_cast<void*>(&mock_u2i);
  return nullptr;
}

void test_upscaler_gpu_and_policy() {
  using namespace pal;

  // RenderPolicy
  RendererPreference rp = RendererPreference::Auto;
  EXPECT_TRUE(parse_renderer_preference("auto", rp) && rp == RendererPreference::Auto);
  EXPECT_TRUE(parse_renderer_preference("GPU", rp) && rp == RendererPreference::Gpu);
  EXPECT_TRUE(parse_renderer_preference("cpu", rp) && rp == RendererPreference::Cpu);
  EXPECT_TRUE(!parse_renderer_preference("vulkan", rp));

  AspectMode am = AspectMode::Crt4x3;
  EXPECT_TRUE(parse_aspect_mode("4:3", am) && am == AspectMode::Crt4x3);
  EXPECT_TRUE(parse_aspect_mode("16:10", am) && am == AspectMode::Square16x10);
  EXPECT_TRUE(!parse_aspect_mode("16:9", am));
  EXPECT_EQ(std::string(aspect_mode_name(AspectMode::Crt4x3)), "4:3");
  EXPECT_EQ(std::string(aspect_mode_name(AspectMode::Square16x10)), "16:10");
  EXPECT_TRUE(is_software_gl_renderer("llvmpipe (LLVM 19)"));
  EXPECT_TRUE(is_software_gl_renderer("Google SwiftShader"));
  EXPECT_TRUE(!is_software_gl_renderer("NVIDIA GeForce RTX 4090"));
  EXPECT_TRUE(should_probe_opengl(RendererPreference::Auto, false));
  EXPECT_TRUE(!should_probe_opengl(RendererPreference::Cpu, false));
  EXPECT_TRUE(!should_probe_opengl(RendererPreference::Auto, true));

  GlCapabilities caps{true, true, 3, 3, 4096, "AMD Radeon RX"};
  EXPECT_EQ(select_render_backend(RendererPreference::Auto, caps), RenderBackendKind::OpenGL33);
  EXPECT_EQ(select_render_backend(RendererPreference::Cpu, caps), RenderBackendKind::SdlRenderer);
  GlCapabilities sw_caps{true, true, 3, 3, 4096, "llvmpipe"};
  EXPECT_EQ(select_render_backend(RendererPreference::Auto, sw_caps), RenderBackendKind::SdlRenderer);
  EXPECT_EQ(select_render_backend(RendererPreference::Gpu, sw_caps), RenderBackendKind::OpenGL33);

  EXPECT_EQ(select_render_profile(RendererPreference::Cpu, "opengl", ""), RenderProfile::Software);
  EXPECT_EQ(select_render_profile(RendererPreference::Auto, "opengl", "RTX"), RenderProfile::Hardware);
  EXPECT_TRUE(select_vsync(RenderProfile::Hardware, 60));
  EXPECT_TRUE(!select_vsync(RenderProfile::Software, 60));
  EXPECT_TRUE(use_dummy_video_driver(true, nullptr));
  EXPECT_TRUE(!use_dummy_video_driver(false, nullptr));
  EXPECT_TRUE(preferred_render_driver(true) != nullptr);
  EXPECT_TRUE(preferred_render_driver(false) != nullptr);

  const ViewportRect vp43 = compute_aspect_viewport(1920, 1080, AspectMode::Crt4x3);
  EXPECT_EQ(vp43.w, 1440);
  EXPECT_EQ(vp43.h, 1080);
  const ViewportRect vp1610 = compute_aspect_viewport(1920, 1080, AspectMode::Square16x10);
  EXPECT_EQ(vp1610.w, 1728);
  EXPECT_EQ(vp1610.h, 1080);

  // Upscaler across all 5 modes + TileRowSpans & BoundingBox + GlyphLayer4x
  VgaMode13Video vid;
  for (int y = 0; y < 200; ++y) {
    for (int x = 0; x < 320; ++x) {
      const std::uint8_t idx = static_cast<std::uint8_t>(((x / 4) + (y / 4) * 3 + ((x + y) & 1)) & 0xFF);
      vid.vram_write8(static_cast<std::uint32_t>(y * 320 + x), idx);
    }
  }
  vid.mark_glyph_rect(16, 16, 16, 16);
  vid.latch_frame();

  ThreadPool pool(4);
  PixelUpscaler up(4);
  up.set_thread_pool(&pool);
  for (const char* name : {"nearest", "sharp2x", "sharp4x", "scale2x", "xbr2x", "xbr4x"}) {
    UpscaleMode m = UpscaleMode::Nearest;
    EXPECT_TRUE(PixelUpscaler::parse_mode(name, m));
    up.set_mode(m);
    up.set_dirty_policy(UpscaleDirtyPolicy::TileRowSpans);
    const UpscaleDirtyRect dr = up.upscale_from_video(vid, nullptr, true);
    EXPECT_TRUE(dr.has_changes);
    EXPECT_EQ(up.output_width(), 320 * PixelUpscaler::scale_factor_for(m));
    EXPECT_EQ(up.output_height(), 200 * PixelUpscaler::scale_factor_for(m));
  }
  // Partial dirty update
  vid.vram_write8(50 * 320 + 60, 0xFFu);
  vid.latch_frame();
  const UpscaleDirtyRect pdr = up.upscale_from_video(vid, nullptr, false);
  EXPECT_TRUE(pdr.has_changes);
  EXPECT_TRUE(up.last_dirty_tile_count() < 10);
  up.set_dirty_policy(UpscaleDirtyPolicy::BoundingBox);
  vid.vram_write8(10 * 320 + 10, 0xAAu);
  vid.latch_frame();
  EXPECT_TRUE(up.upscale_from_video(vid, nullptr, false).has_changes);
  EXPECT_EQ(up.cycle_mode(), UpscaleMode::Nearest);

  // Per-pixel glyph exclusion: glyph pixels stay solid unscaled blocks while
  // adjacent background pixels never bleed the glyph color outward.
  {
    std::array<std::uint8_t, VgaMode13Video::kVisibleBytes> src{};
    src.fill(1u);  // blue background
    // Draw a crisp 3-pixel diagonal white stroke (index 2) masked as glyph
    std::array<std::uint8_t, VgaMode13Video::kVisibleBytes> gmask{};
    for (int k = 0; k < 3; ++k) {
      src[(32 + k) * 320 + (32 + k)] = 2u;
      gmask[(32 + k) * 320 + (32 + k)] = 1u;
    }
    std::array<std::uint32_t, 256> pal{};
    pal[1] = 0xFF102080u;
    pal[2] = 0xFFFFFFFFu;
    for (UpscaleMode mode : {UpscaleMode::Scale2x, UpscaleMode::Xbr2x,
                             UpscaleMode::Xbr4x}) {
      PixelUpscaler mup(2);
      mup.set_mode(mode);
      mup.upscale_full_buffer(src.data(), pal, nullptr, nullptr, gmask.data());
      const int s = PixelUpscaler::scale_factor_for(mode);
      const int ow = mup.output_width();
      for (int y = 30; y <= 36; ++y) {
        for (int x = 30; x <= 36; ++x) {
          const std::uint32_t expect = pal[src[y * 320 + x]];
          for (int sy = 0; sy < s; ++sy) {
            for (int sx = 0; sx < s; ++sx) {
              EXPECT_EQ(mup.output_argb()[(y * s + sy) * ow + (x * s + sx)], expect);
            }
          }
        }
      }
    }
  }

  // PresentTracker + FrameProfiler
  PresentTracker pt;
  EXPECT_TRUE(PresentTracker::needs_new_texture(false, 0, 0, UpscaleMode::Nearest, 320, 200, UpscaleMode::Nearest));
  pt.texture_replaced();
  EXPECT_TRUE(pt.finish_upload(1u, 100u));
  pt.presented();
  EXPECT_TRUE(!pt.finish_upload(2u, 0u));
  pt.request_redraw();
  EXPECT_TRUE(pt.finish_upload(3u, 0u));
  EXPECT_TRUE(pt.take_scale_fallback(UpscaleMode::Xbr4x));
  EXPECT_TRUE(!pt.take_scale_fallback(UpscaleMode::Xbr4x));
  EXPECT_TRUE(!pt.take_scale_fallback(UpscaleMode::Nearest));

  TempDir td("pal_prof");
  FrameProfiler prof;
  EXPECT_TRUE(prof.open(td.path / "profile.tsv"));
  EXPECT_TRUE(prof.enabled());
  prof.write(FrameProfileRow{.frame = 1, .guest_instrs = 1234});
  prof.flush();

  // FrameMailbox & GpuFrameMailbox
  FrameMailbox fm;
  fm.set_thread_pool(&pool);
  std::vector<std::uint32_t> argb(320 * 200, 0xFF112233u);
  UpscaleDirtyRect full{true, true, 0, 0, 320, 200};
  fm.publish(argb, 320, 200, UpscaleMode::Nearest,
             std::span<const UpscaleDirtyRect>(&full, 1), HostStatus{}, FrameProfileRow{});
  const auto* slot = fm.acquire();
  EXPECT_TRUE(slot != nullptr && slot->gen == 1u);
  std::vector<UpscaleDirtyRect> rects;
  EXPECT_TRUE(FrameMailbox::changed_rects(*slot, 0u, rects) > 0u);

  GpuFrameMailbox gfm;
  gfm.set_thread_pool(&pool);
  GpuVideoInput gvi{
      .src_w = 320, .src_h = 200, .mode = UpscaleMode::Xbr4x,
      .vram = vid.latched_vram().data(),
      .vram_tile_gen = vid.latched_vram_tile_gen().data(),
      .palette_argb = &vid.latched_palette_argb(),
      .palette_gen = vid.palette_generation(),
      .glyph_tiles = vid.latched_glyph_tiles().data(),
      .glyph_tile_gen = vid.latched_glyph_tile_gen().data(),
      .glyph_gen = vid.latched_glyph_generation(),
  };
  GpuTextInput gti{};
  gfm.publish(gvi, gti, true, HostStatus{}, FrameProfileRow{});
  const auto* gslot = gfm.acquire();
  EXPECT_TRUE(gslot != nullptr && gslot->gen == 1u);

  // FrameMailbox / GpuFrameMailbox bounds & concurrent TSan stress tests
  {
    UpscaleDirtyRect extreme{true, false, -100, -100, 100000, 100000};
    fm.publish(argb, 320, 200, UpscaleMode::Nearest,
               std::span<const UpscaleDirtyRect>(&extreme, 1), HostStatus{}, FrameProfileRow{});
    EXPECT_TRUE(fm.acquire() != nullptr);

    GpuVideoInput bad_gvi = gvi;
    bad_gvi.src_w = 400;  // > 320 rejected
    gfm.publish(bad_gvi, gti, true, HostStatus{}, FrameProfileRow{});
    EXPECT_TRUE(gfm.acquire() == nullptr);

    std::atomic<bool> stop_mb{false};
    std::atomic<int> fm_got{0}, gfm_got{0};
    std::thread mb_cons([&]() {
      while (!stop_mb.load(std::memory_order_acquire)) {
        if (fm.acquire() != nullptr) fm_got.fetch_add(1, std::memory_order_relaxed);
        if (gfm.acquire() != nullptr) gfm_got.fetch_add(1, std::memory_order_relaxed);
        std::this_thread::yield();
      }
      if (fm.acquire() != nullptr) fm_got.fetch_add(1, std::memory_order_relaxed);
      if (gfm.acquire() != nullptr) gfm_got.fetch_add(1, std::memory_order_relaxed);
    });
    for (int i = 0; i < 64; ++i) {
      fm.publish(argb, 320, 200, UpscaleMode::Nearest,
                 std::span<const UpscaleDirtyRect>(&full, 1), HostStatus{}, FrameProfileRow{});
      gfm.publish(gvi, gti, false, HostStatus{}, FrameProfileRow{});
    }
    stop_mb.store(true, std::memory_order_release);
    mb_cons.join();
    EXPECT_TRUE(fm_got.load() > 0 && gfm_got.load() > 0);
  }

  // GlLoader + GlShaders + GlRenderer mock tests (with handle-leak tracking!)
  int maj = 0, min = 0;
  EXPECT_TRUE(gpu::parse_gl_version("3.3.0 NVIDIA 550.0", maj, min) && maj == 3 && min == 3);
  EXPECT_TRUE(gpu::parse_gl_version("4.6 (Core Profile)", maj, min) && maj == 4 && min == 6);
  EXPECT_TRUE(!gpu::parse_gl_version("invalid", maj, min));
  EXPECT_TRUE(gpu::fullscreen_vertex_shader_src() != nullptr);
  EXPECT_TRUE(gpu::upscale_composite_fragment_shader_src() != nullptr);
  EXPECT_TRUE(gpu::present_fragment_shader_src() != nullptr);

  gpu::GlProcs procs;
  std::string missing;
  EXPECT_TRUE(!procs.load([](const char*) -> void* { return nullptr; }, &missing));
  EXPECT_TRUE(!missing.empty());
  // Windows wglGetProcAddress error sentinel pointers (1, 2, 3, -1) must be rejected
  EXPECT_TRUE(!procs.load(
      [](const char*) -> void* { return reinterpret_cast<void*>(std::uintptr_t(1)); },
      &missing));
  EXPECT_TRUE(!procs.load(
      [](const char*) -> void* { return reinterpret_cast<void*>(std::uintptr_t(2)); },
      &missing));
  EXPECT_TRUE(!procs.load(
      [](const char*) -> void* { return reinterpret_cast<void*>(std::uintptr_t(3)); },
      &missing));
  EXPECT_TRUE(!procs.load(
      [](const char*) -> void* { return reinterpret_cast<void*>(~std::uintptr_t(0)); },
      &missing));
  EXPECT_TRUE(procs.load(&mock_gl_get_proc, &missing));

  MockGlState mstate;
  g_mock_gl = &mstate;
  {
    gpu::GlRenderer rend;
    std::string gerr;
    EXPECT_TRUE(rend.init(procs, &gerr));
    EXPECT_TRUE(rend.initialized());
    const auto res = rend.upload_and_compose(*gslot);
    EXPECT_TRUE(res.ok && res.recomposed);
    EXPECT_EQ(rend.composed_width(), 1280);
    EXPECT_EQ(rend.composed_height(), 800);
    rend.present(1280, 960, 0, 0, 1280, 960);
    std::vector<std::uint32_t> rb;
    EXPECT_TRUE(rend.readback_composed_argb(rb));
    EXPECT_EQ(rb.size(), 1280u * 800u);
    // Readback GL error failure path
    mstate.fail_read_err = 0x0502u;
    EXPECT_TRUE(!rend.readback_composed_argb(rb));
    mstate.fail_read_err = 0u;
    rend.reset_tracking();
    rend.shutdown();
    EXPECT_TRUE(!rend.initialized());
    EXPECT_EQ(mstate.live_objects.size(), 0u);

    // Partial init failure paths must leak zero GL handles:
    // (a) 2nd shader (FS) compile fail after VS succeeded
    mstate.compile_calls = 0;
    mstate.fail_compile_on_call = 2;
    EXPECT_TRUE(!rend.init(procs, &gerr));
    EXPECT_EQ(mstate.live_objects.size(), 0u);
    mstate.fail_compile_on_call = 0;

    // (b) 2nd program (present) link fail after compose program succeeded
    mstate.link_calls = 0;
    mstate.fail_link_on_call = 2;
    EXPECT_TRUE(!rend.init(procs, &gerr));
    EXPECT_EQ(mstate.live_objects.size(), 0u);
    mstate.fail_link_on_call = 0;

    // (c) All-shader compile fail, link fail, incomplete FBO
    mstate.compile_ok = 0;
    EXPECT_TRUE(!rend.init(procs, &gerr));
    EXPECT_EQ(mstate.live_objects.size(), 0u);
    mstate.compile_ok = 1;
    mstate.link_ok = 0;
    EXPECT_TRUE(!rend.init(procs, &gerr));
    EXPECT_EQ(mstate.live_objects.size(), 0u);
    mstate.link_ok = 1;
    EXPECT_TRUE(rend.init(procs, &gerr));
    mstate.fbo_status = 0x8CD6u;
    EXPECT_TRUE(!rend.upload_and_compose(*gslot).ok);
    mstate.fbo_status = gpu::kGlFramebufferComplete;
    rend.shutdown();
    EXPECT_EQ(mstate.live_objects.size(), 0u);
  }
  g_mock_gl = nullptr;

  // Live OpenGL 3.3 Core GPU vs CPU pixel-exact parity test (runs on non-sanitizer
  // desktop hosts with an OpenGL 3.3 context; skipped under ASan/TSan so real X11/
  // Wayland/fontconfig/pango drivers do not introduce third-party leaks/races).
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
  constexpr bool kSkipLiveDesktopGl = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
  constexpr bool kSkipLiveDesktopGl = true;
#else
  constexpr bool kSkipLiveDesktopGl = false;
#endif
#else
  constexpr bool kSkipLiveDesktopGl = false;
#endif
  if (!kSkipLiveDesktopGl && SDL_Init(SDL_INIT_VIDEO) == 0) {
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_Window* win = SDL_CreateWindow("pal_gl_parity", 0, 0, 64, 64,
                                       SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    SDL_GLContext ctx = win ? SDL_GL_CreateContext(win) : nullptr;
    if (ctx != nullptr) {
      gpu::GlProcs real_gl;
      const bool loaded_gl =
          real_gl.load([](const char* n) { return SDL_GL_GetProcAddress(n); });
      EXPECT_TRUE(loaded_gl);
      if (loaded_gl) {
        gpu::GlRenderer gl_rend;
        const bool init_ok = gl_rend.init(real_gl);
        EXPECT_TRUE(init_ok);
        if (init_ok) {
          // Prepare synthetic 4x text overlay with matching VRAM fg + shadow pixels
          GlyphLayer4x gl_glyphs;
          std::array<std::uint8_t, 30> gbits{};
          for (int r = 0; r < 15; ++r) {
            gbits[static_cast<std::size_t>(r * 2)] = 0x55u;
            gbits[static_cast<std::size_t>(r * 2 + 1)] = 0xAAu;
            const std::uint16_t row_bits =
                (static_cast<std::uint16_t>(0x55u) << 8) | 0xAAu;
            for (int c = 0; c < 15; ++c) {
              if ((row_bits >> (15 - c)) & 1u) {
                vid.vram_write8(static_cast<std::uint32_t>((20 + r) * 320 + (20 + c)), 0x0Fu);
                vid.vram_write8(static_cast<std::uint32_t>((20 + r + 1) * 320 + (20 + c + 1)), 0u);
              }
            }
          }
          gl_glyphs.on_big5_glyph_15x15(20, 20, gbits, 0x0Fu, true, 0u, 0xA000u, vid);
          vid.latch_frame();
          gl_glyphs.sync_and_latch(vid);
          EXPECT_TRUE(gl_glyphs.has_active_glyphs());

          auto make_live_gvi = [&](UpscaleMode mode) {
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
          auto make_live_gti = [&]() {
            return GpuTextInput{
                .active = gl_glyphs.has_hd_overlay(),
                .text_4x_argb =
                    gl_glyphs.has_hd_overlay() ? gl_glyphs.latched_argb().data()
                                               : nullptr,
                .text_tile_gen = gl_glyphs.latched_tile_gen().data(),
                .text_gen = gl_glyphs.generation(),
            };
          };

          for (FontScaleMode fmode :
               {FontScaleMode::Hd4x, FontScaleMode::Unscaled}) {
            gl_glyphs.set_mode(fmode);
            gl_glyphs.sync_and_latch(vid);
            for (UpscaleMode mode : {UpscaleMode::Nearest, UpscaleMode::Sharp2x,
                                     UpscaleMode::Sharp4x, UpscaleMode::Scale2x,
                                     UpscaleMode::Xbr2x, UpscaleMode::Xbr4x}) {
              PixelUpscaler cpu_up(2);
              cpu_up.set_mode(mode);
              cpu_up.upscale_full_buffer(
                  vid.latched_vram().data(), vid.latched_palette_argb(),
                  &vid.latched_glyph_tiles(),
                  gl_glyphs.has_hd_overlay() ? gl_glyphs.latched_argb().data()
                                             : nullptr,
                  vid.latched_glyph_mask().data());

              GpuFrameMailbox pm;
              pm.publish(make_live_gvi(mode), make_live_gti(), true, HostStatus{},
                         FrameProfileRow{});
              const auto* ps = pm.acquire();
              EXPECT_TRUE(gl_rend.upload_and_compose(*ps).ok);
              std::vector<std::uint32_t> gpu_argb;
              EXPECT_TRUE(gl_rend.readback_composed_argb(gpu_argb));
              EXPECT_EQ(gpu_argb.size(), cpu_up.output_argb().size());
              std::size_t diffs = 0;
              for (std::size_t i = 0; i < gpu_argb.size(); ++i) {
                if (gpu_argb[i] != cpu_up.output_argb()[i]) ++diffs;
              }
              EXPECT_EQ(diffs, 0u);
            }
          }
          gl_glyphs.set_mode(FontScaleMode::Hd4x);
          gl_glyphs.sync_and_latch(vid);

          // Incremental scissored dirty-tile parity check in Xbr4x mode
          {
            PixelUpscaler cpu_inc(2);
            cpu_inc.set_mode(UpscaleMode::Xbr4x);
            (void)cpu_inc.upscale_from_video(vid, &gl_glyphs, true);

            GpuFrameMailbox pm_inc;
            pm_inc.publish(make_live_gvi(UpscaleMode::Xbr4x), make_live_gti(),
                           true, HostStatus{}, FrameProfileRow{});
            EXPECT_TRUE(gl_rend.upload_and_compose(*pm_inc.acquire()).ok);

            vid.vram_write8(120u * 320u + 140u, 0x3Eu);
            vid.latch_frame();
            gl_glyphs.sync_and_latch(vid);
            (void)cpu_inc.upscale_from_video(vid, &gl_glyphs, false);

            pm_inc.publish(make_live_gvi(UpscaleMode::Xbr4x), make_live_gti(),
                           false, HostStatus{}, FrameProfileRow{});
            const auto up_inc = gl_rend.upload_and_compose(*pm_inc.acquire());
            EXPECT_TRUE(up_inc.ok && up_inc.recomposed);
            std::vector<std::uint32_t> gpu_inc;
            EXPECT_TRUE(gl_rend.readback_composed_argb(gpu_inc));
            EXPECT_EQ(gpu_inc.size(), cpu_inc.output_argb().size());
            std::size_t diffs = 0;
            for (std::size_t i = 0; i < gpu_inc.size(); ++i) {
              if (gpu_inc[i] != cpu_inc.output_argb()[i]) ++diffs;
            }
            EXPECT_EQ(diffs, 0u);
          }
          gl_rend.shutdown();
        }
      }
      SDL_GL_DeleteContext(ctx);
    }
    if (win) SDL_DestroyWindow(win);
    SDL_Quit();
  }
}

// ============================================================================
// 8. RuntimeCli, EmuSession/EmuThread, and Headless SdlHost End-to-End
// ============================================================================
void test_cli_session_and_host() {
  using namespace pal;

  // Full CLI option coverage
  {
    std::ostringstream out, err;
    ParsedRuntimeCli p;
    const std::vector<std::string> args = {
        "pal-linux",
        "--game-dir", "/tmp/g",
        "--save-dir=/tmp/s",
        "--load-save", "15",
        "--exe", "PAL!.EXE",
        "--skip-intro",
        "--scale", "xbr2x",
        "--aspect=16:10",
        "--no-hd-font",
        "--window-scale", "3",
        "--speed", "2",
        "--music-vol", "80",
        "--sfx-vol=60",
        "--wasd",
        "--fullscreen",
        "--windowed",
        "--no-mouse-warp",
        "--renderer", "cpu",
        "--threads", "2",
        "--headless-script", "frames:2;quit",
        "--deterministic",
        "--profile-frames", "/tmp/p.tsv",
        "--cheat-preset", "story",
        "--cheat-god",
        "--cheat-inf-hp",
        "--cheat-inf-mp",
        "--cheat-one-hit",
        "--cheat-cash", "50000",
        "--cheat-inf-cash",
        "--cheat-max-stats",
        "--cheat-all-items",
        "--cheat-inf-items",
        "--cheat-all-spells",
        "--cheat-no-encounters",
        "--cheat-noclip",
        "--cheat-travel",
        "--cheat-warp", "suzhou:12,34,1",
        "--cheat-warp-enter",
        "--cheat-xp-mult", "4",
        "--cheat-gold-mult=8",
    };
    EXPECT_EQ(parse_runtime_cli(args, "pal-linux", p, out, err), 0);
    EXPECT_EQ(p.opts.upscale_mode, UpscaleMode::Xbr2x);
    EXPECT_EQ(p.opts.aspect_mode, AspectMode::Square16x10);
    EXPECT_EQ(p.opts.font_scale_mode, FontScaleMode::Unscaled);
    EXPECT_EQ(p.opts.window_scale, 3);
    EXPECT_EQ(p.opts.speed_multiplier, 2);
    EXPECT_EQ(p.opts.music_vol, 80);
    EXPECT_EQ(p.opts.sfx_vol, 60);
    EXPECT_TRUE(p.opts.wasd_movement && p.opts.skip_intro && !p.opts.mouse_warp);
    EXPECT_EQ(p.opts.renderer, RendererPreference::Cpu);
    EXPECT_EQ(p.opts.threads, 2u);
    EXPECT_EQ(p.opts.cheats.start_cash.value_or(0), 50000u);
    EXPECT_TRUE(p.opts.cheats.travel && p.opts.cheats.travel_enabled());
    EXPECT_TRUE(p.opts.cheats.initial_warp.has_value());
    EXPECT_EQ(p.opts.cheats.initial_warp->scene_id, 23u);
    EXPECT_TRUE(p.opts.cheats.initial_warp->has_explicit_pos);
    EXPECT_EQ(p.opts.cheats.initial_warp->tile_x, 12u);
    EXPECT_EQ(p.opts.cheats.initial_warp->tile_y, 34u);
    EXPECT_EQ(p.opts.cheats.initial_warp->half_h, 1u);
    EXPECT_TRUE(p.opts.cheats.warp_run_enter_script);
    EXPECT_TRUE(p.opts.cheats.initial_warp->run_enter_script);
    EXPECT_EQ(p.opts.cheats.xp_mult, 4);
    EXPECT_EQ(p.opts.cheats.gold_mult, 8);
  }

  // --cheat-warp alone implies --cheat-travel; --cheat-warp-enter propagates
  // to initial_warp regardless of flag order and errors cleanly without --cheat-warp.
  {
    std::ostringstream out, err;
    ParsedRuntimeCli p;
    EXPECT_EQ(parse_runtime_cli({"pal-linux", "--cheat-warp", "suzhou"},
                                "pal-linux", p, out, err),
              0);
    EXPECT_TRUE(p.opts.cheats.travel);
    EXPECT_TRUE(p.opts.cheats.travel_enabled());
    EXPECT_TRUE(p.opts.cheats.initial_warp.has_value());
    EXPECT_EQ(p.opts.cheats.initial_warp->scene_id, 23u);
    EXPECT_TRUE(!p.opts.cheats.initial_warp->has_explicit_pos);
    EXPECT_TRUE(!p.opts.cheats.initial_warp->run_enter_script);
    EXPECT_TRUE(!p.opts.cheats.warp_run_enter_script);

    ParsedRuntimeCli p2;
    EXPECT_EQ(parse_runtime_cli(
                  {"pal-linux", "--cheat-warp-enter", "--cheat-warp=181:10,20,1"},
                  "pal-linux", p2, out, err),
              0);
    EXPECT_TRUE(p2.opts.cheats.travel);
    EXPECT_TRUE(p2.opts.cheats.travel_enabled());
    EXPECT_TRUE(p2.opts.cheats.warp_run_enter_script);
    EXPECT_TRUE(p2.opts.cheats.initial_warp.has_value());
    EXPECT_EQ(p2.opts.cheats.initial_warp->scene_id, 181u);
    EXPECT_TRUE(p2.opts.cheats.initial_warp->has_explicit_pos);
    EXPECT_EQ(p2.opts.cheats.initial_warp->tile_x, 10u);
    EXPECT_EQ(p2.opts.cheats.initial_warp->tile_y, 20u);
    EXPECT_EQ(p2.opts.cheats.initial_warp->half_h, 1u);
    EXPECT_TRUE(p2.opts.cheats.initial_warp->run_enter_script);

    std::ostringstream out3, err3;
    ParsedRuntimeCli p3;
    EXPECT_EQ(parse_runtime_cli({"pal-linux", "--cheat-warp-enter"}, "pal-linux",
                                p3, out3, err3),
              2);
    EXPECT_TRUE(err3.str().find("--cheat-warp-enter requires --cheat-warp") !=
                std::string::npos);

    std::ostringstream out4, err4;
    ParsedRuntimeCli p4;
    EXPECT_EQ(parse_runtime_cli(
                  {"pal-linux", "--cheat-travel", "--cheat-warp-enter"},
                  "pal-linux", p4, out4, err4),
              2);
    EXPECT_TRUE(err4.str().find("--cheat-warp-enter requires --cheat-warp") !=
                std::string::npos);
  }

  // Default scale & font scaling CLI options
  {
    std::ostringstream out, err;
    ParsedRuntimeCli p;
    EXPECT_EQ(parse_runtime_cli({"pal-linux"}, "pal-linux", p, out, err), 0);
    EXPECT_EQ(p.opts.upscale_mode, UpscaleMode::Sharp4x);
    EXPECT_EQ(p.opts.font_scale_mode, FontScaleMode::Unscaled);

    EXPECT_EQ(parse_runtime_cli({"pal-linux", "--scale", "sharp4x"},
                                "pal-linux", p, out, err),
              0);
    EXPECT_EQ(p.opts.upscale_mode, UpscaleMode::Sharp4x);

    EXPECT_EQ(parse_runtime_cli({"pal-linux", "--scale=sharp-4x"},
                                "pal-linux", p, out, err),
              0);
    EXPECT_EQ(p.opts.upscale_mode, UpscaleMode::Sharp4x);

    EXPECT_EQ(parse_runtime_cli({"pal-linux", "--scale-font"}, "pal-linux", p,
                                out, err),
              0);
    EXPECT_EQ(p.opts.font_scale_mode, FontScaleMode::Scaled);

    EXPECT_EQ(parse_runtime_cli({"pal-linux", "--hd-font"}, "pal-linux", p, out,
                                err),
              0);
    EXPECT_EQ(p.opts.font_scale_mode, FontScaleMode::Hd4x);

    EXPECT_EQ(parse_runtime_cli({"pal-linux", "--hd-font", "--no-scale-font"},
                                "pal-linux", p, out, err),
              0);
    EXPECT_EQ(p.opts.font_scale_mode, FontScaleMode::Unscaled);
  }

  // Error branches
  for (const std::vector<std::string>& bad : std::vector<std::vector<std::string>>{
           {"pal", "--unknown"},
           {"pal", "--scale"},
           {"pal", "--scale="},
           {"pal", "--scale", ""},
           {"pal", "--headless-script", ""},
           {"pal", "--scale", "bad"},
           {"pal", "--aspect", "bad"},
           {"pal", "--window-scale", "99"},
           {"pal", "--speed", "3"},
           {"pal", "--music-vol", "200"},
           {"pal", "--sfx-vol", "-5"},
           {"pal", "--renderer", "bad"},
           {"pal", "--threads", "999"},
           {"pal", "--cheat-preset", "bad"},
           {"pal", "--cheat-cash", "-1"},
           {"pal", "--cheat-xp-mult", "0"},
           {"pal", "--cheat-gold-mult", "101"},
           {"pal", "--cheat-warp"},
           {"pal", "--cheat-warp="},
           {"pal", "--cheat-warp", ""},
           {"pal", "--cheat-warp", "999"},
           {"pal", "--cheat-warp", "not-a-place"},
           {"pal", "--cheat-warp", "suzhou:bad"},
           {"pal", "--cheat-warp", "suzhou:10,20,"},
           {"pal", "--cheat-warp-enter"},
           {"pal", "--deterministic"},
       }) {
    std::ostringstream out, err;
    ParsedRuntimeCli p;
    EXPECT_EQ(parse_runtime_cli(bad, "pal", p, out, err), 2);
  }

  // Headless SdlHost end-to-end running a synthetic Mode 13h DOS COM executable!
  TempDir td("pal_host");
  const auto gdir = td.path / "game";
  const auto sdir = td.path / "save";
  std::filesystem::create_directories(gdir);
  std::filesystem::create_directories(sdir);
  // Synthetic PAL!.EXE (actually a COM image: set Mode 13h, paint VRAM, loop polling INT 16h)
  const std::vector<std::uint8_t> com = {
      0xB8, 0x13, 0x00,        // mov ax, 0013h
      0xCD, 0x10,              // int 10h
      0xB8, 0x00, 0xA0,        // mov ax, 0xA000
      0x8E, 0xC0,              // mov es, ax
      0x31, 0xFF,              // xor di, di
      0xB0, 0x2A,              // mov al, 0x2A
      0xB9, 0x00, 0x10,        // mov cx, 4096
      0xF3, 0xAA,              // rep stosb
      // Idle poll loop: INT 16h AH=01h; jz loop; INT 16h AH=00h; jmp loop
      0xB4, 0x01, 0xCD, 0x16, 0x74, 0xFA,
      0xB4, 0x00, 0xCD, 0x16, 0xEB, 0xF4,
  };
  write_bytes(gdir / "TEST.COM", com);

  const auto shot = td.path / "shot.png";
  const auto prof_tsv = td.path / "prof.tsv";
  std::ostringstream out, err;
  const std::string script =
      "frames:3;wait_idle:20;wait_ms:20;key:space;hold:up:3;keydown:lshift;"
      "keyup:lshift;move:100:80;click:100:80;rclick:120:90;speed:4;scale:scale2x;"
      "aspect:16:10;reset_audio_peak;screenshot:" +
      util::path_to_utf8(shot) + ";stats;quit";
  const std::vector<std::string> run_args = {
      "pal-linux",
      "--game-dir", util::path_to_utf8(gdir),
      "--save-dir", util::path_to_utf8(sdir),
      "--exe", "TEST.COM",
      "--profile-frames", util::path_to_utf8(prof_tsv),
      "--headless-script", script,
      "--deterministic",
  };
  EXPECT_EQ(run_runtime_cli(run_args, "pal-linux", td.path / "pal-linux",
                            out, err, false),
            0);
  EXPECT_TRUE(std::filesystem::exists(shot));
  EXPECT_TRUE(std::filesystem::exists(prof_tsv));

  // Headless screenshot to unwritable path (regular file as parent dir) must return non-zero
  {
    const auto shot_blocker = td.path / "shot_parent_blocker";
    write_bytes(shot_blocker, {'x'});
    std::ostringstream o2, e2;
    const std::vector<std::string> bad_shot_args = {
        "pal-linux",
        "--game-dir", util::path_to_utf8(gdir),
        "--save-dir", util::path_to_utf8(sdir),
        "--exe", "TEST.COM",
        "--headless-script",
        "frames:1;screenshot:" + util::path_to_utf8(shot_blocker / "bad.png") + ";quit",
    };
    EXPECT_TRUE(run_runtime_cli(bad_shot_args, "pal-linux", td.path / "pal-linux",
                                o2, e2, false) != 0);
  }
  // Explicit --save-dir pointing to a regular file must fail with exit 1
  {
    const auto save_blocker = td.path / "save_file_blocker";
    write_bytes(save_blocker, {'x'});
    std::ostringstream o2, e2;
    const std::vector<std::string> bad_save_args = {
        "pal-linux",
        "--game-dir", util::path_to_utf8(gdir),
        "--save-dir", util::path_to_utf8(save_blocker),
        "--exe", "TEST.COM",
        "--headless-script", "quit",
    };
    EXPECT_EQ(run_runtime_cli(bad_save_args, "pal-linux", td.path / "pal-linux",
                              o2, e2, false),
              1);
    EXPECT_TRUE(e2.str().find("not writable") != std::string::npos);
  }
#ifndef _WIN32
  // Interactive save-isolation failure when home & exe_dir/saves are unavailable -> exit 1
  {
    const auto blk = td.path / "home_blocker";
    write_bytes(blk, {'x'});
    const std::string blk_u8 = util::path_to_utf8(blk);
    ScopedEnvVar e_xdg("XDG_DATA_HOME", blk_u8.c_str());
    ScopedEnvVar e_home("HOME", blk_u8.c_str());
    std::ostringstream o2, e2;
    const std::vector<std::string> iso_fail_args = {
        "pal-linux",
        "--game-dir", util::path_to_utf8(gdir),
        "--exe", "TEST.COM",
    };
    EXPECT_EQ(run_runtime_cli(iso_fail_args, "pal-linux", gdir / "pal-linux",
                              o2, e2, false),
              1);
    EXPECT_TRUE(e2.str().find("Failed to create writable user save directory") !=
                std::string::npos);
  }
#endif

  // EmuSession + EmuThread CPU and GPU loops (generous timeout + state assertions)
  {
    MachineConfig mcfg;
    mcfg.game_dir = gdir;
    mcfg.save_dir = sdir;
    mcfg.exe_name = "TEST.COM";
    mcfg.deterministic = true;
    X86Machine m(mcfg);
    EXPECT_TRUE(m.boot("TEST.COM"));
    PixelUpscaler up(2);
    up.set_mode(UpscaleMode::Nearest);
    EmuSession sess(m, up);
    HostCommandQueue cmds;
    FrameMailbox mb;
    EmuThread th;
    EmuSession::LoopOptions lopts;
    lopts.drain_audio = true;
    lopts.profiling = true;
    // Double-start guard: starting a second body on an active EmuThread must
    // cleanly shut down the first thread without terminating.
    th.start(
        [](const std::atomic<bool>& stop_flag) {
          while (!stop_flag.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          }
        },
        mb);
    th.start(sess, mb, cmds, lopts);
    cmds.push(HostCmd::key_scancode(0x39u, true));
    cmds.push(HostCmd::key_scancode(0x39u, false));
    cmds.push(HostCmd::mouse_pos(100, 50));
    cmds.push(HostCmd::mouse_button(0, true));
    cmds.push(HostCmd::mouse_button(0, false));
    cmds.push(HostCmd::set_scale(UpscaleMode::Nearest));
    cmds.push(HostCmd::simple(HostCmdType::CycleScale));
    cmds.push(HostCmd::simple(HostCmdType::CycleSpeed));
    cmds.push(HostCmd::set_turbo(true));
    cmds.push(HostCmd::set_turbo(false));
    cmds.push(HostCmd::simple(HostCmdType::ReleaseAllKeys));
    cmds.push(HostCmd::simple(HostCmdType::MarkAllDirty));
    cmds.push(HostCmd::set_drain_audio(true));
    const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    const FrameMailbox::Slot* sl = nullptr;
    bool saw_cycled = false;
    while (std::chrono::steady_clock::now() < dl) {
      if (mb.wait_for_fresh_until(std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(50))) {
        sl = mb.acquire();
        if (sl != nullptr && sl->status.mode == UpscaleMode::Sharp2x &&
            sl->status.speed_multiplier == 2) {
          saw_cycled = true;
          break;
        }
      }
    }
    EXPECT_TRUE(sl != nullptr);
    EXPECT_TRUE(saw_cycled);
    // Stop without explicit Quit command must also terminate cleanly
    th.stop();
    EXPECT_TRUE(!th.running());
  }
  {
    MachineConfig mcfg;
    mcfg.game_dir = gdir;
    mcfg.save_dir = sdir;
    mcfg.exe_name = "TEST.COM";
    mcfg.deterministic = true;
    X86Machine m(mcfg);
    EXPECT_TRUE(m.boot("TEST.COM"));
    PixelUpscaler up(2);
    up.set_mode(UpscaleMode::Nearest);
    EmuSession sess(m, up);
    HostCommandQueue cmds;
    GpuFrameMailbox gmb;
    EmuThread th;
    EmuSession::LoopOptions lopts;
    lopts.drain_audio = true;
    lopts.profiling = true;
    th.start(sess, gmb, cmds, lopts);
    const bool ready = gmb.wait_for_fresh_until(
        std::chrono::steady_clock::now() + std::chrono::seconds(5));
    const auto* sl = gmb.acquire();
    EXPECT_TRUE(ready && sl != nullptr);
    cmds.push(HostCmd::simple(HostCmdType::Quit));
    th.stop();
  }
}

}  // namespace

void run_extended_coverage_tests(int& passed, int& failures);

int main() {
  test_utilities();
  test_manifest_and_vfs();
  test_xms_ems_input();
  test_video_glyphs_audio();
  test_dos_and_machine();
  test_cheats();
  test_upscaler_gpu_and_policy();
  test_cli_session_and_host();
  int ext_passed = 0;
  int ext_failures = 0;
  run_extended_coverage_tests(ext_passed, ext_failures);
  g_passed.fetch_add(ext_passed, std::memory_order_relaxed);
  g_failures.fetch_add(ext_failures, std::memory_order_relaxed);

  const int total_failures = g_failures.load(std::memory_order_relaxed);
  const int total_passed = g_passed.load(std::memory_order_relaxed);
  if (total_failures > 0) {
    std::cerr << "[pal_tests] FAILED (" << total_failures << " failures, "
              << total_passed << " checks passed)\n";
    return 1;
  }
  std::cout << "[pal_tests] ALL PASSED (" << total_passed << " checks)\n";
  return 0;
}
