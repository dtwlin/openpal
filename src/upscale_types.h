#pragma once

#include <cstdint>

namespace pal {

enum class UpscaleMode : int {
  Nearest = 0,  // 320x200 (1x)
  Sharp2x = 1,  // 640x400 (2x integer + GPU linear downsample = Sharp-Bilinear)
  Sharp4x = 2,  // 1280x800 (4x integer + GPU linear downsample = Sharp-Bilinear 4x)
  Scale2x = 3,  // 640x400 (2x EPX)
  Xbr2x = 4,    // 640x400 (2x dither/glyph-guarded xBR)
  Xbr4x = 5,    // 1280x800 (4x dither/glyph-guarded xBR)
};

enum class FontScaleMode : std::uint8_t {
  Unscaled = 0,  // Crisp 1x DOS bitmap pixels (excluded from xBR/Scale2x & EPX)
  Scaled = 1,    // Scale font pixels with active --scale upscaler
  Hd4x = 2,      // 4x EPX + anti-aliased Big5 high-DPI font overlay
};

constexpr const char* font_scale_mode_name(FontScaleMode mode) noexcept {
  switch (mode) {
    case FontScaleMode::Unscaled:
      return "unscaled";
    case FontScaleMode::Scaled:
      return "scaled";
    case FontScaleMode::Hd4x:
      return "hd4x";
  }
  return "unscaled";
}

struct UpscaleDirtyRect {
  bool has_changes = false;
  bool resized = false;
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
};

}  // namespace pal
