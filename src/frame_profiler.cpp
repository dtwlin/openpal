#include "frame_profiler.h"

#include <algorithm>
#include <cstddef>
#include <cstring>

namespace pal {
namespace {

constexpr std::size_t kProfileBufferBytes = 65536u;

std::FILE* open_profile_file(const std::filesystem::path& path) {
#ifdef _WIN32
  return _wfopen(path.c_str(), L"wb");
#else
  return std::fopen(path.c_str(), "wb");
#endif
}

}  // namespace

FrameProfiler::~FrameProfiler() { close(); }

bool FrameProfiler::open(const std::filesystem::path& path) {
  close();
  std::FILE* fp = open_profile_file(path);
  if (fp == nullptr) {
    return false;
  }
  if (!buf_) {
    buf_ = std::make_unique<char[]>(kProfileBufferBytes);
  }
  std::setvbuf(fp, buf_.get(), _IOFBF, kProfileBufferBytes);

  static constexpr char kHeader[] =
      "frame\tguest_instrs\trun_frame_ms\tbudget_capped\tyield_reason\t"
      "upscale_ms\tcomposite_ms\tupload_ms\tpresent_ms\tdirty_tiles\t"
      "dirty_px\n";
  constexpr std::size_t kHeaderLen = sizeof(kHeader) - 1u;
  if (std::fwrite(kHeader, 1u, kHeaderLen, fp) != kHeaderLen ||
      std::ferror(fp) != 0) {
    std::fclose(fp);
    return false;
  }
  fp_ = fp;
  return true;
}

void FrameProfiler::write(const FrameProfileRow& r) {
  if (fp_ == nullptr) {
    return;
  }
  char line[256];
  const char* reason = (r.yield_reason != nullptr) ? r.yield_reason : "none";
  const int n = std::snprintf(
      line, sizeof(line),
      "%llu\t%llu\t%.3f\t%d\t%s\t%.3f\t%.3f\t%.3f\t%.3f\t%d\t%llu\n",
      static_cast<unsigned long long>(r.frame),
      static_cast<unsigned long long>(r.guest_instrs), r.run_frame_ms,
      r.budget_capped ? 1 : 0, reason, r.upscale_ms, r.composite_ms,
      r.upload_ms, r.present_ms, r.dirty_tiles,
      static_cast<unsigned long long>(r.dirty_px));
  if (n > 0) {
    const std::size_t len =
        std::min<std::size_t>(static_cast<std::size_t>(n), sizeof(line) - 1u);
    std::fwrite(line, 1u, len, fp_);
  }
}

void FrameProfiler::flush() {
  if (fp_ != nullptr) {
    std::fflush(fp_);
  }
}

void FrameProfiler::close() noexcept {
  if (fp_ != nullptr) {
    std::fclose(fp_);
    fp_ = nullptr;
  }
}

}  // namespace pal
