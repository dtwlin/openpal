#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>

namespace pal::png_io {

// Saves a top-down `w x h` `0xAARRGGBB` ARGB buffer as an 8-bit RGBA PNG.
bool save_argb_png(const std::filesystem::path& path, int w, int h,
                   const std::uint32_t* argb);

// Loads an 8-bit PNG into a top-down `0xAARRGGBB` ARGB buffer.
bool load_argb_png(const std::filesystem::path& path, int& out_w, int& out_h,
                   std::vector<std::uint32_t>& out_argb);

}  // namespace pal::png_io
