#include "util/png_io.h"

#include <png.h>

#include <csetjmp>
#include <cstdio>
#include <filesystem>
#include <vector>

#if defined(__GNUC__) || defined(__clang__)
#define PAL_PNG_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define PAL_PNG_NOINLINE __declspec(noinline)
#else
#define PAL_PNG_NOINLINE
#endif

namespace pal::png_io {
namespace {

constexpr int kMaxPngDim = 8192;

std::FILE* open_file_binary(const std::filesystem::path& path, bool write) {
#ifdef _WIN32
  return _wfopen(path.c_str(), write ? L"wb" : L"rb");
#else
  return std::fopen(path.c_str(), write ? "wb" : "rb");
#endif
}

struct PngWriteState {
  std::FILE* fp = nullptr;
  png_structp png_ptr = nullptr;
  png_infop info_ptr = nullptr;
  std::vector<std::uint8_t> rgba_row;

  ~PngWriteState() {
    if (png_ptr != nullptr) {
      png_destroy_write_struct(&png_ptr,
                               info_ptr != nullptr ? &info_ptr : nullptr);
    }
    if (fp != nullptr) {
      std::fclose(fp);
    }
  }
};

struct PngReadState {
  std::FILE* fp = nullptr;
  png_structp png_ptr = nullptr;
  png_infop info_ptr = nullptr;
  std::vector<std::uint8_t> rgba;
  std::vector<png_bytep> row_ptrs;
  int width = 0;
  int height = 0;

  ~PngReadState() {
    if (png_ptr != nullptr) {
      png_destroy_read_struct(&png_ptr,
                              info_ptr != nullptr ? &info_ptr : nullptr,
                              nullptr);
    }
    if (fp != nullptr) {
      std::fclose(fp);
    }
  }
};

// Isolated setjmp frames: contain zero automatic objects with non-trivial
// destructors and never read locals modified after setjmp on longjmp return.
PAL_PNG_NOINLINE bool write_png_body(PngWriteState* s, int w, int h,
                                     const std::uint32_t* argb) {
  if (setjmp(png_jmpbuf(s->png_ptr))) {
    return false;
  }

  png_init_io(s->png_ptr, s->fp);
  png_set_IHDR(s->png_ptr, s->info_ptr, static_cast<png_uint_32>(w),
               static_cast<png_uint_32>(h), 8, PNG_COLOR_TYPE_RGBA,
               PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
               PNG_FILTER_TYPE_DEFAULT);
  png_write_info(s->png_ptr, s->info_ptr);

  std::uint8_t* row = s->rgba_row.data();
  for (int y = 0; y < h; ++y) {
    const std::uint32_t* src = argb + static_cast<std::size_t>(y) * w;
    for (int x = 0; x < w; ++x) {
      const std::uint32_t px = src[x];
      row[static_cast<std::size_t>(x) * 4u + 0u] =
          static_cast<std::uint8_t>((px >> 16) & 0xFFu);
      row[static_cast<std::size_t>(x) * 4u + 1u] =
          static_cast<std::uint8_t>((px >> 8) & 0xFFu);
      row[static_cast<std::size_t>(x) * 4u + 2u] =
          static_cast<std::uint8_t>(px & 0xFFu);
      row[static_cast<std::size_t>(x) * 4u + 3u] =
          static_cast<std::uint8_t>((px >> 24) & 0xFFu);
    }
    png_write_row(s->png_ptr, row);
  }

  png_write_end(s->png_ptr, nullptr);
  return true;
}

PAL_PNG_NOINLINE bool read_png_header(PngReadState* s) {
  if (setjmp(png_jmpbuf(s->png_ptr))) {
    return false;
  }

  png_init_io(s->png_ptr, s->fp);
  png_set_sig_bytes(s->png_ptr, 8);
  png_read_info(s->png_ptr, s->info_ptr);

  const png_uint_32 w = png_get_image_width(s->png_ptr, s->info_ptr);
  const png_uint_32 h = png_get_image_height(s->png_ptr, s->info_ptr);
  const int bit_depth = png_get_bit_depth(s->png_ptr, s->info_ptr);
  const int color_type = png_get_color_type(s->png_ptr, s->info_ptr);
  if (w == 0 || h == 0 || w > static_cast<png_uint_32>(kMaxPngDim) ||
      h > static_cast<png_uint_32>(kMaxPngDim)) {
    return false;
  }

  if (bit_depth == 16) png_set_strip_16(s->png_ptr);
  if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(s->png_ptr);
  if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) {
    png_set_expand_gray_1_2_4_to_8(s->png_ptr);
  }
  if (png_get_valid(s->png_ptr, s->info_ptr, PNG_INFO_tRNS)) {
    png_set_tRNS_to_alpha(s->png_ptr);
  }
  if (color_type == PNG_COLOR_TYPE_RGB || color_type == PNG_COLOR_TYPE_GRAY ||
      color_type == PNG_COLOR_TYPE_PALETTE) {
    png_set_filler(s->png_ptr, 0xFF, PNG_FILLER_AFTER);
  }
  if (color_type == PNG_COLOR_TYPE_GRAY ||
      color_type == PNG_COLOR_TYPE_GRAY_ALPHA) {
    png_set_gray_to_rgb(s->png_ptr);
  }
  png_read_update_info(s->png_ptr, s->info_ptr);

  const std::size_t expected_rowbytes = static_cast<std::size_t>(w) * 4u;
  if (png_get_rowbytes(s->png_ptr, s->info_ptr) != expected_rowbytes ||
      png_get_channels(s->png_ptr, s->info_ptr) != 4u) {
    return false;
  }

  s->width = static_cast<int>(w);
  s->height = static_cast<int>(h);
  return true;
}

PAL_PNG_NOINLINE bool read_png_pixels(PngReadState* s) {
  if (setjmp(png_jmpbuf(s->png_ptr))) {
    return false;
  }
  png_read_image(s->png_ptr, s->row_ptrs.data());
  png_read_end(s->png_ptr, nullptr);
  return true;
}

}  // namespace

bool save_argb_png(const std::filesystem::path& path, int w, int h,
                   const std::uint32_t* argb) {
  if (w <= 0 || h <= 0 || w > kMaxPngDim || h > kMaxPngDim || argb == nullptr) {
    return false;
  }
  std::error_code ec;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), ec);
  }

  PngWriteState st;
  st.fp = open_file_binary(path, true);
  if (st.fp == nullptr) {
    return false;
  }

  st.png_ptr =
      png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
  if (st.png_ptr == nullptr) {
    return false;
  }
  st.info_ptr = png_create_info_struct(st.png_ptr);
  if (st.info_ptr == nullptr) {
    return false;
  }

  st.rgba_row.resize(static_cast<std::size_t>(w) * 4u);
  if (!write_png_body(&st, w, h, argb)) {
    return false;
  }

  png_destroy_write_struct(&st.png_ptr, &st.info_ptr);
  std::FILE* fp = st.fp;
  st.fp = nullptr;
  const bool io_ok = (std::ferror(fp) == 0);
  const bool close_ok = (std::fclose(fp) == 0);
  return io_ok && close_ok;
}

bool load_argb_png(const std::filesystem::path& path, int& out_w, int& out_h,
                   std::vector<std::uint32_t>& out_argb) {
  out_w = 0;
  out_h = 0;
  out_argb.clear();

  PngReadState st;
  st.fp = open_file_binary(path, false);
  if (st.fp == nullptr) {
    return false;
  }

  std::uint8_t sig[8]{};
  if (std::fread(sig, 1, 8, st.fp) != 8 || png_sig_cmp(sig, 0, 8) != 0) {
    return false;
  }

  st.png_ptr =
      png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
  if (st.png_ptr == nullptr) {
    return false;
  }
  st.info_ptr = png_create_info_struct(st.png_ptr);
  if (st.info_ptr == nullptr) {
    return false;
  }

  if (!read_png_header(&st)) {
    return false;
  }

  const auto w = static_cast<std::size_t>(st.width);
  const auto h = static_cast<std::size_t>(st.height);
  st.rgba.resize(w * h * 4u);
  st.row_ptrs.resize(h);
  for (std::size_t y = 0; y < h; ++y) {
    st.row_ptrs[y] = st.rgba.data() + y * w * 4u;
  }

  if (!read_png_pixels(&st)) {
    return false;
  }

  png_destroy_read_struct(&st.png_ptr, &st.info_ptr, nullptr);
  std::fclose(st.fp);
  st.fp = nullptr;

  out_w = st.width;
  out_h = st.height;
  out_argb.resize(w * h);
  for (std::size_t i = 0; i < out_argb.size(); ++i) {
    const std::uint32_t r = st.rgba[i * 4u + 0u];
    const std::uint32_t g = st.rgba[i * 4u + 1u];
    const std::uint32_t b = st.rgba[i * 4u + 2u];
    const std::uint32_t a = st.rgba[i * 4u + 3u];
    out_argb[i] = (a << 24) | (r << 16) | (g << 8) | b;
  }
  return true;
}

}  // namespace pal::png_io
