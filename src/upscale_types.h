#pragma once

#include <cstdint>

namespace pal {

enum class UpscaleMode : int {
  Nearest = 0,  // 320x200 (1x)
  Sharp2x = 1,  // 640x400 (2x integer + GPU linear downsample = Sharp-Bilinear)
  Scale2x = 2,  // 640x400 (2x EPX)
  Xbr2x = 3,    // 640x400 (2x dither/glyph-guarded xBR)
  Xbr4x = 4,    // 1280x800 (4x dither/glyph-guarded xBR + native 4x Big5 text)
};

struct UpscaleDirtyRect {
  bool has_changes = false;
  bool resized = false;
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
};

}  // namespace pal
