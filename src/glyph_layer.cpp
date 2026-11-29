#include "glyph_layer.h"

#include <algorithm>
#include <cstring>

#include "util/simd_blend.h"

namespace pal {
namespace {

inline void epx_pixel(std::uint8_t P, std::uint8_t A, std::uint8_t B,
                      std::uint8_t C, std::uint8_t D, std::uint8_t* drow0,
                      std::uint8_t* drow1, int dx) noexcept {
  std::uint8_t e0 = P;
  std::uint8_t e1 = P;
  std::uint8_t e2 = P;
  std::uint8_t e3 = P;
  if (C == A && C != D && A != B) e0 = A;
  if (A == B && A != C && B != D) e1 = B;
  if (D == C && D != B && C != A) e2 = C;
  if (B == D && B != A && D != C) e3 = D;
  drow0[dx] = e0;
  drow0[dx + 1] = e1;
  drow1[dx] = e2;
  drow1[dx + 1] = e3;
}

// 2x Scale2x/EPX corner-smoothing step on a binary mask (0 or 255).
void upscale_binary_2x(const std::uint8_t* src, int sw, int sh,
                       std::uint8_t* dst) {
  const int dw = sw * 2;
  auto at = [&](int x, int y) noexcept -> std::uint8_t {
    if (x < 0 || x >= sw || y < 0 || y >= sh) {
      return 0u;
    }
    return src[static_cast<std::size_t>(y * sw + x)];
  };

  for (int y = 0; y < sh; ++y) {
    std::uint8_t* const drow0 = dst + static_cast<std::size_t>((y * 2) * dw);
    std::uint8_t* const drow1 = drow0 + dw;
    if (y > 0 && y + 1 < sh) {
      const std::uint8_t* const rm = src + static_cast<std::size_t>((y - 1) * sw);
      const std::uint8_t* const r0 = rm + sw;
      const std::uint8_t* const rp = r0 + sw;
      epx_pixel(r0[0], rm[0], (sw > 1) ? r0[1] : 0u, 0u, rp[0], drow0, drow1,
                0);
      for (int x = 1; x + 1 < sw; ++x) {
        epx_pixel(r0[x], rm[x], r0[x + 1], r0[x - 1], rp[x], drow0, drow1,
                  x * 2);
      }
      if (sw > 1) {
        const int x = sw - 1;
        epx_pixel(r0[x], rm[x], 0u, r0[x - 1], rp[x], drow0, drow1, x * 2);
      }
    } else {
      for (int x = 0; x < sw; ++x) {
        epx_pixel(at(x, y), at(x, y - 1), at(x + 1, y), at(x - 1, y),
                  at(x, y + 1), drow0, drow1, x * 2);
      }
    }
  }
}

inline std::uint8_t smooth_eval(int c, int card, int diag) noexcept {
  // 16-tap tent kernel weighted toward center.
  int v = (c * 10 + card * 2 + diag) / 22;
  // Preserve crisp stroke cores (push >235 to 255, suppress <24 to 0).
  if (c == 255 && card >= 510) {
    v = 255;
  } else if (v < 24) {
    v = 0;
  } else if (v > 235) {
    v = 255;
  }
  return static_cast<std::uint8_t>(std::clamp(v, 0, 255));
}

// Mild 3x3 edge anti-aliasing preserving 100% solid interior strokes while
// softening 45-degree diagonal stair-steps in 4x Big5 calligraphy.
void smooth_mask_4x(const std::uint8_t* src, int w, int h, std::uint8_t* dst) {
  auto at = [&](int x, int y) noexcept -> int {
    if (x < 0 || x >= w || y < 0 || y >= h) {
      return 0;
    }
    return src[static_cast<std::size_t>(y * w + x)];
  };
  for (int y = 0; y < h; ++y) {
    std::uint8_t* const drow = dst + static_cast<std::size_t>(y * w);
    if (y > 0 && y + 1 < h) {
      const std::uint8_t* const rm = src + static_cast<std::size_t>((y - 1) * w);
      const std::uint8_t* const r0 = rm + w;
      const std::uint8_t* const rp = r0 + w;
      drow[0] = smooth_eval(
          r0[0], ((w > 1) ? r0[1] : 0) + rm[0] + rp[0],
          (w > 1) ? (rm[1] + rp[1]) : 0);
      for (int x = 1; x + 1 < w; ++x) {
        const int c = r0[x];
        const int card = r0[x - 1] + r0[x + 1] + rm[x] + rp[x];
        const int diag = rm[x - 1] + rm[x + 1] + rp[x - 1] + rp[x + 1];
        drow[x] = smooth_eval(c, card, diag);
      }
      if (w > 1) {
        const int x = w - 1;
        drow[x] = smooth_eval(r0[x], r0[x - 1] + rm[x] + rp[x],
                              rm[x - 1] + rp[x - 1]);
      }
    } else {
      for (int x = 0; x < w; ++x) {
        const int c = at(x, y);
        const int card =
            at(x - 1, y) + at(x + 1, y) + at(x, y - 1) + at(x, y + 1);
        const int diag = at(x - 1, y - 1) + at(x + 1, y - 1) +
                         at(x - 1, y + 1) + at(x + 1, y + 1);
        drow[x] = smooth_eval(c, card, diag);
      }
    }
  }
}

}  // namespace

void GlyphLayer4x::Canvas::ensure_cells() {
  if (cells.empty()) {
    cells.assign(VgaMode13Video::kVisibleBytes, LogicalCell{});
  }
}

void GlyphLayer4x::Canvas::ensure_cov() {
  if (cov.empty()) {
    cov.assign(
        static_cast<std::size_t>(kWidth) * static_cast<std::size_t>(kHeight),
        0u);
  }
}

void GlyphLayer4x::Canvas::clear_tile(int tx, int ty) noexcept {
  const int lx0 = tx * 16;
  const int ly0 = ty * 16;
  const int lx1 = std::min(VgaMode13Video::kWidth, lx0 + 16);
  const int ly1 = std::min(VgaMode13Video::kHeight, ly0 + 16);
  if (!cells.empty()) {
    const std::size_t cell_span = static_cast<std::size_t>(lx1 - lx0);
    for (int ly = ly0; ly < ly1; ++ly) {
      std::fill_n(cells.data() + static_cast<std::size_t>(
                                     ly * VgaMode13Video::kWidth + lx0),
                  cell_span, LogicalCell{});
    }
  }
  if (!cov.empty()) {
    const int sx0 = lx0 * kScale;
    const int sy0 = ly0 * kScale;
    const int sy1 = ly1 * kScale;
    const std::size_t cov_span = static_cast<std::size_t>((lx1 - lx0) * kScale);
    for (int sy = sy0; sy < sy1; ++sy) {
      std::memset(cov.data() + static_cast<std::size_t>(sy * kWidth + sx0), 0,
                  cov_span * sizeof(std::uint16_t));
    }
  }
}

void GlyphLayer4x::Canvas::clear() {
  if (active_tile_count > 0) {
    for (int ty = 0; ty < kTilesY; ++ty) {
      for (int tx = 0; tx < kTilesX; ++tx) {
        const std::size_t tidx = static_cast<std::size_t>(ty * kTilesX + tx);
        if (active_tiles[tidx] != 0u) {
          clear_tile(tx, ty);
          active_tiles[tidx] = 0u;
          dirty_tiles[tidx] = 1u;
          has_dirty = true;
        }
      }
    }
    active_tile_count = 0;
  }
}

GlyphLayer4x::GlyphLayer4x() {
  front_.seg = 0xA000u;
  for (Canvas& b : backs_) {
    b.seg = 0x0000u;
  }
}

void GlyphLayer4x::ensure_latched_argb() {
  if (latched_argb_.empty()) {
    latched_argb_.assign(
        static_cast<std::size_t>(kWidth) * static_cast<std::size_t>(kHeight),
        0u);
  }
}

GlyphLayer4x::Canvas* GlyphLayer4x::find_back(std::uint16_t seg) noexcept {
  if (seg == 0u || seg == 0xA000u) {
    return nullptr;
  }
  for (Canvas& b : backs_) {
    if (b.seg == seg) {
      b.last_used = ++back_use_clock_;
      return &b;
    }
  }
  return nullptr;
}

GlyphLayer4x::Canvas& GlyphLayer4x::get_or_alloc_back(std::uint16_t seg) {
  if (Canvas* existing = find_back(seg); existing != nullptr) {
    return *existing;
  }
  Canvas* victim = &backs_[0];
  for (Canvas& b : backs_) {
    if (b.seg == 0u) {
      victim = &b;
      break;
    }
    if (b.last_used < victim->last_used) {
      victim = &b;
    }
  }
  victim->clear();
  victim->seg = seg;
  victim->last_used = ++back_use_clock_;
  return *victim;
}

void GlyphLayer4x::reset() {
  front_.clear();
  for (Canvas& b : backs_) {
    b.clear();
    b.seg = 0x0000u;
    b.last_used = 0u;
  }
  if (!latched_argb_.empty() && latched_hd_active_count_ > 0) {
    for (int ty = 0; ty < kTilesY; ++ty) {
      const int sy0 = ty * 16 * kScale;
      const int sy1 = std::min(kHeight, sy0 + 16 * kScale);
      for (int tx = 0; tx < kTilesX; ++tx) {
        const std::size_t tidx = static_cast<std::size_t>(ty * kTilesX + tx);
        if (latched_hd_tiles_[tidx] != 0u) {
          const int sx0 = tx * 16 * kScale;
          const std::size_t span =
              static_cast<std::size_t>(std::min(kWidth, sx0 + 16 * kScale) - sx0);
          for (int sy = sy0; sy < sy1; ++sy) {
            std::memset(
                latched_argb_.data() + static_cast<std::size_t>(sy * kWidth + sx0),
                0, span * sizeof(std::uint32_t));
          }
        }
      }
    }
  }
  latched_active_tiles_.fill(0u);
  latched_hd_tiles_.fill(0u);
  front_.dirty_tiles.fill(0u);
  front_.has_dirty = false;
  ++latched_gen_;
  latched_tile_gen_.fill(latched_gen_);
  latched_active_count_ = 0;
  latched_hd_active_count_ = 0;
  last_palette_gen_ = 0u;
  last_video_ = nullptr;
  last_vram_gen_ = 0u;
  last_vram_tile_gen_.fill(0u);
}

void GlyphLayer4x::clear_logical_cell(Canvas& dst, int lx, int ly) noexcept {
  if (!dst.cells.empty()) {
    const std::size_t cidx =
        static_cast<std::size_t>(ly * VgaMode13Video::kWidth + lx);
    dst.cells[cidx] = LogicalCell{};
  }
  if (dst.cov.empty()) {
    return;
  }
  const int sx0 = lx * kScale;
  const int sy0 = ly * kScale;
  for (int dy = 0; dy < kScale; ++dy) {
    std::uint16_t* row =
        dst.cov.data() + static_cast<std::size_t>((sy0 + dy) * kWidth + sx0);
    row[0] = 0u;
    row[1] = 0u;
    row[2] = 0u;
    row[3] = 0u;
  }
}

void GlyphLayer4x::stamp_bitmap_4x(Canvas& dst, int x, int y, int bw, int bh,
                                   const std::uint8_t* pad1,
                                   std::uint8_t fg_color, bool with_shadow,
                                   std::uint8_t style_mode,
                                   const std::uint8_t* dst_surface_64k) {
  if (bw <= 0 || bh <= 0 || bw > 16 || bh > 16) {
    return;
  }
  const std::uint8_t style = static_cast<std::uint8_t>(style_mode & 0x07u);
  const int pw = bw + 2;
  auto bit_at = [&](int c, int r) noexcept -> bool {
    return c >= 0 && c < bw && r >= 0 && r < bh &&
           pad1[static_cast<std::size_t>((r + 1) * pw + (c + 1))] != 0u;
  };

  if (style == 2u) {
    // PAL style 2 darkens the low 4-bit luminance nibble of each covered pixel
    // in-place (used for disabled spells/items). Track exact expected darkened
    // VRAM indices when the pre-write surface is supplied so xBR/Scale2x leave
    // disabled text crisp and unscaled without applying a solid 4x HD overlay.
    if (dst_surface_64k == nullptr) {
      return;
    }
    dst.ensure_cells();
    for (int ly_rel = 0; ly_rel < bh; ++ly_rel) {
      const int ly = y + ly_rel;
      if (ly < 0 || ly >= VgaMode13Video::kHeight) {
        continue;
      }
      for (int lx_rel = 0; lx_rel < bw; ++lx_rel) {
        const int lx = x + lx_rel;
        if (lx < 0 || lx >= VgaMode13Video::kWidth || !bit_at(lx_rel, ly_rel)) {
          continue;
        }
        const std::size_t cidx =
            static_cast<std::size_t>(ly * VgaMode13Video::kWidth + lx);
        const std::uint8_t orig = dst_surface_64k[cidx];
        const std::uint8_t dimmed = static_cast<std::uint8_t>(
            (orig & 0xF0u) | ((orig & 0x0Fu) >> 1));
        if (!dst.cov.empty()) {
          clear_logical_cell(dst, lx, ly);
        }
        LogicalCell& cell = dst.cells[cidx];
        cell.flags = LogicalCell::kFlagPrimary;
        cell.fg_idx = dimmed;
        cell.expect_primary = dimmed;

        const int tx = lx >> 4;
        const int ty = ly >> 4;
        const std::size_t tidx = static_cast<std::size_t>(ty * kTilesX + tx);
        if (dst.active_tiles[tidx] == 0u) {
          dst.active_tiles[tidx] = 1u;
          ++dst.active_tile_count;
        }
        dst.dirty_tiles[tidx] = 1u;
        dst.has_dirty = true;
      }
    }
    return;
  }

  dst.ensure_cells();
  const bool build_hd = (mode_ == FontScaleMode::Hd4x);
  const bool has_gradient = (style == 1u || style == 5u);
  const bool eff_shadow = with_shadow && (style != 3u);

  const int ph = bh + 2;
  const int w2 = pw * 2;
  const int h2 = ph * 2;
  const int w4 = w2 * 2;
  const int h4 = h2 * 2;
  std::uint8_t mask4[72 * 72];
  if (build_hd) {
    dst.ensure_cov();
    std::uint8_t mask2[36 * 36];
    upscale_binary_2x(pad1, pw, ph, mask2);
    std::uint8_t mask4_raw[72 * 72];
    upscale_binary_2x(mask2, w2, h2, mask4_raw);
    smooth_mask_4x(mask4_raw, w4, h4, mask4);
  }

  // Drop shadow extends 1 logical pixel (+1, +1) down-right when enabled.
  const int eff_w = eff_shadow ? (bw + 1) : bw;
  const int eff_h = eff_shadow ? (bh + 1) : bh;

  for (int ly_rel = 0; ly_rel < eff_h; ++ly_rel) {
    const int ly = y + ly_rel;
    if (ly < 0 || ly >= VgaMode13Video::kHeight) {
      continue;
    }
    // PAL styles 1 & 5 apply a vertical metallic gradient: rows 0..5 use
    // `fg_color`, then rows 6..14 decrement palette index by 1 per row.
    const std::uint8_t row_fg =
        (has_gradient && ly_rel >= 6)
            ? static_cast<std::uint8_t>(fg_color -
                                        static_cast<std::uint8_t>(ly_rel - 5))
            : fg_color;
    for (int lx_rel = 0; lx_rel < eff_w; ++lx_rel) {
      const int lx = x + lx_rel;
      if (lx < 0 || lx >= VgaMode13Video::kWidth) {
        continue;
      }

      const bool has_fg_1x = bit_at(lx_rel, ly_rel);
      const bool has_sh_1x =
          eff_shadow && (bit_at(lx_rel - 1, ly_rel) ||
                         bit_at(lx_rel, ly_rel - 1) ||
                         bit_at(lx_rel - 1, ly_rel - 1));
      if (!has_fg_1x && !has_sh_1x) {
        continue;
      }

      const std::size_t cidx =
          static_cast<std::size_t>(ly * VgaMode13Video::kWidth + lx);
      LogicalCell& cell = dst.cells[cidx];
      const bool preserve_shadow =
          ((cell.flags & (LogicalCell::kFlagPrimary | LogicalCell::kFlagShadow)) ==
           LogicalCell::kFlagShadow);
      cell.flags = static_cast<std::uint8_t>(
          (has_fg_1x ? LogicalCell::kFlagPrimary : 0u) |
          ((has_sh_1x || preserve_shadow) ? LogicalCell::kFlagShadow : 0u) |
          (build_hd ? LogicalCell::kFlagHdCov : 0u));
      cell.fg_idx = row_fg;
      cell.expect_primary = has_fg_1x ? row_fg : 0u;

      if (build_hd) {
        const int sx_base = lx * kScale;
        const int sy_base = ly * kScale;
        const int mx0 = (lx_rel + 1) * kScale;
        const int my0 = (ly_rel + 1) * kScale;
        for (int sub_y = 0; sub_y < kScale; ++sub_y) {
          const int my = my0 + sub_y;
          const int smy = my - 3;
          std::uint16_t* const cov_row =
              dst.cov.data() +
              static_cast<std::size_t>((sy_base + sub_y) * kWidth + sx_base);
          for (int sub_x = 0; sub_x < kScale; ++sub_x) {
            const int mx = mx0 + sub_x;
            std::uint8_t fg_a = 0u;
            if (mx >= 0 && mx < w4 && my >= 0 && my < h4) {
              fg_a = mask4[static_cast<std::size_t>(my * w4 + mx)];
            }

            std::uint8_t sh_a = 0u;
            if (eff_shadow) {
              // 3-subpixel offset gives a crisp, balanced high-DPI drop shadow.
              const int smx = mx - 3;
              if (smx >= 0 && smx < w4 && smy >= 0 && smy < h4) {
                sh_a = static_cast<std::uint8_t>(simd::div255(
                    static_cast<std::uint32_t>(
                        mask4[static_cast<std::size_t>(smy * w4 + smx)]) *
                    195u));
              }
            }

            const std::uint8_t old_sh =
                static_cast<std::uint8_t>((cov_row[sub_x] >> 8) & 0xFFu);
            const std::uint8_t new_sh =
                preserve_shadow ? std::max(old_sh, sh_a) : sh_a;
            cov_row[sub_x] = static_cast<std::uint16_t>(
                fg_a | (static_cast<std::uint16_t>(new_sh) << 8));
          }
        }
      }

      const int tx = lx >> 4;
      const int ty = ly >> 4;
      const std::size_t tidx = static_cast<std::size_t>(ty * kTilesX + tx);
      if (dst.active_tiles[tidx] == 0u) {
        dst.active_tiles[tidx] = 1u;
        ++dst.active_tile_count;
      }
      dst.dirty_tiles[tidx] = 1u;
      dst.has_dirty = true;
    }
  }
}

void GlyphLayer4x::stamp_padded_4x(int x, int y, int bw, int bh,
                                   const std::uint8_t* pad1,
                                   std::uint8_t fg_color, bool with_shadow,
                                   std::uint8_t style_mode,
                                   std::uint16_t dst_seg,
                                   VgaMode13Video& video,
                                   const std::uint8_t* dst_surface_64k) {
  (void)video;
  if (dst_seg == 0xA000u) {
    stamp_bitmap_4x(front_, x, y, bw, bh, pad1, fg_color, with_shadow,
                    style_mode, dst_surface_64k);
  } else {
    Canvas& back = get_or_alloc_back(dst_seg);
    stamp_bitmap_4x(back, x, y, bw, bh, pad1, fg_color, with_shadow,
                    style_mode, dst_surface_64k);
  }
}

void GlyphLayer4x::on_big5_glyph_15x15(int x, int y,
                                       std::span<const std::uint8_t> bitmap_30b,
                                       std::uint8_t fg_color, bool with_shadow,
                                       std::uint8_t style_mode,
                                       std::uint16_t dst_seg,
                                       VgaMode13Video& video,
                                       const std::uint8_t* dst_surface_64k) {
  if (!enabled() || bitmap_30b.size() < 30u) {
    return;
  }
  constexpr int kBw = 15;
  constexpr int kBh = 15;
  constexpr int kPw = kBw + 2;
  std::array<std::uint8_t, kPw * (kBh + 2)> pad1{};
  for (int row = 0; row < kBh; ++row) {
    const std::uint16_t word =
        (static_cast<std::uint16_t>(
             bitmap_30b[static_cast<std::size_t>(row * 2)])
         << 8) |
        static_cast<std::uint16_t>(
            bitmap_30b[static_cast<std::size_t>(row * 2 + 1)]);
    std::uint8_t* const dst_row =
        pad1.data() + static_cast<std::size_t>((row + 1) * kPw + 1);
    for (int col = 0; col < kBw; ++col) {
      dst_row[col] = ((word >> (15 - col)) & 1u) ? 255u : 0u;
    }
  }
  stamp_padded_4x(x, y, kBw, kBh, pad1.data(), fg_color, with_shadow,
                  style_mode, dst_seg, video, dst_surface_64k);
}

void GlyphLayer4x::on_ascii_glyph_8x15(int x, int y,
                                       std::span<const std::uint8_t> bitmap_15b,
                                       std::uint8_t fg_color, bool with_shadow,
                                       std::uint16_t dst_seg,
                                       VgaMode13Video& video) {
  if (!enabled() || bitmap_15b.size() < 15u) {
    return;
  }
  constexpr int kBw = 8;
  constexpr int kBh = 15;
  constexpr int kPw = kBw + 2;
  std::array<std::uint8_t, kPw * (kBh + 2)> pad1{};
  for (int row = 0; row < kBh; ++row) {
    const std::uint8_t byte = bitmap_15b[static_cast<std::size_t>(row)];
    std::uint8_t* const dst_row =
        pad1.data() + static_cast<std::size_t>((row + 1) * kPw + 1);
    for (int col = 0; col < kBw; ++col) {
      dst_row[col] = ((byte >> (7 - col)) & 1u) ? 255u : 0u;
    }
  }
  stamp_padded_4x(x, y, kBw, kBh, pad1.data(), fg_color, with_shadow, 0u,
                  dst_seg, video);
}

void GlyphLayer4x::on_rle_glyph(int x, int y,
                                std::span<const std::uint8_t> rle_bytes,
                                std::uint16_t dst_seg, VgaMode13Video& video) {
  (void)video;
  if (!enabled() || rle_bytes.size() < 5u) {
    return;
  }
  const int w = static_cast<int>(
      static_cast<std::uint16_t>(rle_bytes[0]) |
      (static_cast<std::uint16_t>(rle_bytes[1]) << 8));
  const int h = static_cast<int>(
      static_cast<std::uint16_t>(rle_bytes[2]) |
      (static_cast<std::uint16_t>(rle_bytes[3]) << 8));
  if (w <= 0 || h <= 0 || w > 32 || h > 32) {
    return;
  }
  const int total = w * h;
  std::array<std::uint8_t, 32 * 32> pixels{};
  std::array<std::uint8_t, 32 * 32> opaque{};
  std::size_t pos = 4u;
  int idx = 0;
  while (idx < total && pos < rle_bytes.size()) {
    const std::uint8_t b = rle_bytes[pos++];
    if ((b & 0x80u) != 0u) {
      const int skip = static_cast<int>(b & 0x7Fu);
      if (skip == 0) {
        break;
      }
      idx += skip;
    } else {
      const int cnt = static_cast<int>(b);
      if (cnt == 0 || pos + static_cast<std::size_t>(cnt) > rle_bytes.size()) {
        break;
      }
      for (int k = 0; k < cnt && idx < total; ++k, ++idx) {
        pixels[static_cast<std::size_t>(idx)] = rle_bytes[pos + static_cast<std::size_t>(k)];
        opaque[static_cast<std::size_t>(idx)] = 1u;
      }
      pos += static_cast<std::size_t>(cnt);
    }
  }

  Canvas& dst = (dst_seg == 0xA000u) ? front_ : get_or_alloc_back(dst_seg);
  dst.ensure_cells();
  auto has_nonzero_neighbor = [&](int cx, int cy) noexcept -> bool {
    for (int dy = -1; dy <= 1; ++dy) {
      const int ny = cy + dy;
      if (ny < 0 || ny >= h) continue;
      for (int dx = -1; dx <= 1; ++dx) {
        if (dx == 0 && dy == 0) continue;
        const int nx = cx + dx;
        if (nx < 0 || nx >= w) continue;
        const std::size_t ni = static_cast<std::size_t>(ny * w + nx);
        if (opaque[ni] != 0u && pixels[ni] != 0u) {
          return true;
        }
      }
    }
    return false;
  };

  for (int row = 0; row < h; ++row) {
    const int ly = y + row;
    if (ly < 0 || ly >= VgaMode13Video::kHeight) {
      continue;
    }
    for (int col = 0; col < w; ++col) {
      const int lx = x + col;
      if (lx < 0 || lx >= VgaMode13Video::kWidth) {
        continue;
      }
      const std::size_t si = static_cast<std::size_t>(row * w + col);
      if (opaque[si] == 0u) {
        continue;
      }
      const std::uint8_t val = pixels[si];
      if (!dst.cov.empty()) {
        clear_logical_cell(dst, lx, ly);
      }
      const std::size_t cidx =
          static_cast<std::size_t>(ly * VgaMode13Video::kWidth + lx);
      LogicalCell& cell = dst.cells[cidx];
      if (val == 0u && has_nonzero_neighbor(col, row)) {
        cell.flags = static_cast<std::uint8_t>(
            LogicalCell::kFlagShadow | LogicalCell::kFlagAnyNeighborShadow);
        cell.fg_idx = 0u;
        cell.expect_primary = 0u;
      } else {
        cell.flags = LogicalCell::kFlagPrimary;
        cell.fg_idx = val;
        cell.expect_primary = val;
      }

      const int tx = lx >> 4;
      const int ty = ly >> 4;
      const std::size_t tidx = static_cast<std::size_t>(ty * kTilesX + tx);
      if (dst.active_tiles[tidx] == 0u) {
        dst.active_tiles[tidx] = 1u;
        ++dst.active_tile_count;
      }
      dst.dirty_tiles[tidx] = 1u;
      dst.has_dirty = true;
    }
  }
}

void GlyphLayer4x::save_front_to_offscreen(std::uint16_t dst_seg,
                                           const VgaMode13Video& video) {
  if (!enabled() || dst_seg == 0u || dst_seg == 0xA000u) {
    return;
  }
  Canvas& dst = get_or_alloc_back(dst_seg);
  if (front_.active_tile_count == 0 || front_.cells.empty()) {
    dst.clear();
    return;
  }
  dst.ensure_cells();
  const bool copy_cov = (mode_ == FontScaleMode::Hd4x && !front_.cov.empty());
  if (copy_cov) {
    dst.ensure_cov();
  }
  const auto& live_vram = video.raw_vram();
  int active_count = 0;
  for (int ty = 0; ty < kTilesY; ++ty) {
    const int ly0 = ty * 16;
    const int ly1 = std::min(VgaMode13Video::kHeight, ly0 + 16);
    const int sy0 = ly0 * kScale;
    const int sy1 = ly1 * kScale;
    for (int tx = 0; tx < kTilesX; ++tx) {
      const std::size_t tidx = static_cast<std::size_t>(ty * kTilesX + tx);
      if (front_.active_tiles[tidx] == 0u) {
        if (dst.active_tiles[tidx] != 0u) {
          dst.clear_tile(tx, ty);
          dst.active_tiles[tidx] = 0u;
        }
        continue;
      }
      const int lx0 = tx * 16;
      const int lx1 = std::min(VgaMode13Video::kWidth, lx0 + 16);
      int live_cells = 0;
      for (int ly = ly0; ly < ly1; ++ly) {
        for (int lx = lx0; lx < lx1; ++lx) {
          const std::size_t cidx =
              static_cast<std::size_t>(ly * VgaMode13Video::kWidth + lx);
          const LogicalCell& sc = front_.cells[cidx];
          bool keep = false;
          if ((sc.flags & LogicalCell::kFlagPrimary) != 0u) {
            keep = (live_vram[cidx] == sc.expect_primary);
          } else if ((sc.flags & LogicalCell::kFlagShadow) != 0u) {
            keep = (live_vram[cidx] == 0u);
          }
          if (keep) {
            dst.cells[cidx] = sc;
            ++live_cells;
          } else {
            dst.cells[cidx] = LogicalCell{};
          }
        }
      }
      if (live_cells > 0) {
        if (copy_cov) {
          const int sx0 = lx0 * kScale;
          const std::size_t cov_span =
              static_cast<std::size_t>((lx1 - lx0) * kScale);
          for (int sy = sy0; sy < sy1; ++sy) {
            const std::size_t off = static_cast<std::size_t>(sy * kWidth + sx0);
            std::memcpy(dst.cov.data() + off, front_.cov.data() + off,
                        cov_span * sizeof(std::uint16_t));
          }
        }
        dst.active_tiles[tidx] = 1u;
        dst.dirty_tiles[tidx] = 1u;
        dst.has_dirty = true;
        ++active_count;
      } else {
        if (dst.active_tiles[tidx] != 0u) {
          dst.clear_tile(tx, ty);
        }
        dst.active_tiles[tidx] = 0u;
      }
    }
  }
  dst.active_tile_count = active_count;
}

void GlyphLayer4x::promote_offscreen_to_front(std::uint16_t src_seg,
                                              VgaMode13Video& video) {
  (void)video;
  if (!enabled()) {
    return;
  }
  Canvas* src = find_back(src_seg);
  if (src == nullptr || src->active_tile_count == 0 || src->cells.empty()) {
    front_.clear();
    return;
  }
  front_.ensure_cells();
  const bool copy_cov = (mode_ == FontScaleMode::Hd4x && !src->cov.empty());
  if (copy_cov) {
    front_.ensure_cov();
  }
  for (int ty = 0; ty < kTilesY; ++ty) {
    const int ly0 = ty * 16;
    const int ly1 = std::min(VgaMode13Video::kHeight, ly0 + 16);
    const int sy0 = ly0 * kScale;
    const int sy1 = ly1 * kScale;
    for (int tx = 0; tx < kTilesX; ++tx) {
      const std::size_t tidx = static_cast<std::size_t>(ty * kTilesX + tx);
      if (src->active_tiles[tidx] != 0u) {
        const int lx0 = tx * 16;
        const int lx1 = std::min(VgaMode13Video::kWidth, lx0 + 16);
        const std::size_t cspan = static_cast<std::size_t>(lx1 - lx0);
        for (int ly = ly0; ly < ly1; ++ly) {
          const std::size_t off =
              static_cast<std::size_t>(ly * VgaMode13Video::kWidth + lx0);
          std::copy_n(src->cells.data() + off, cspan,
                      front_.cells.data() + off);
        }
        if (copy_cov) {
          const int sx0 = lx0 * kScale;
          const std::size_t cov_span =
              static_cast<std::size_t>((lx1 - lx0) * kScale);
          for (int sy = sy0; sy < sy1; ++sy) {
            const std::size_t off = static_cast<std::size_t>(sy * kWidth + sx0);
            std::memcpy(front_.cov.data() + off, src->cov.data() + off,
                        cov_span * sizeof(std::uint16_t));
          }
        }
        front_.active_tiles[tidx] = 1u;
        front_.dirty_tiles[tidx] = 1u;
        front_.has_dirty = true;
      } else if (front_.active_tiles[tidx] != 0u) {
        front_.clear_tile(tx, ty);
        front_.active_tiles[tidx] = 0u;
        front_.dirty_tiles[tidx] = 1u;
        front_.has_dirty = true;
      }
    }
  }
  front_.active_tile_count = src->active_tile_count;
}

void GlyphLayer4x::clear_offscreen(std::uint16_t seg) {
  if (Canvas* b = find_back(seg); b != nullptr) {
    b->clear();
  }
}

void GlyphLayer4x::rebuild_tile_argb(int tx, int ty,
                                     const std::array<std::uint32_t, 256>& pal) {
  ensure_latched_argb();
  const int lx0 = tx * 16;
  const int ly0 = ty * 16;
  const int lx1 = std::min(VgaMode13Video::kWidth, lx0 + 16);
  const int ly1 = std::min(VgaMode13Video::kHeight, ly0 + 16);

  if (front_.active_tiles[static_cast<std::size_t>(ty * kTilesX + tx)] == 0u ||
      front_.cov.empty()) {
    const int sx0 = lx0 * kScale;
    const int sy0 = ly0 * kScale;
    const int sy1 = ly1 * kScale;
    const std::size_t span = static_cast<std::size_t>((lx1 - lx0) * kScale);
    for (int sy = sy0; sy < sy1; ++sy) {
      std::memset(
          latched_argb_.data() + static_cast<std::size_t>(sy * kWidth + sx0), 0,
          span * sizeof(std::uint32_t));
    }
    return;
  }

  // Soft dark shadow derived from black so fade-to-black stays consistent.
  const std::uint32_t sh_rgb = pal[0] & 0x00FFFFFFu;
  const std::uint32_t sh_r = (sh_rgb >> 16) & 0xFFu;
  const std::uint32_t sh_g = (sh_rgb >> 8) & 0xFFu;
  const std::uint32_t sh_b = sh_rgb & 0xFFu;

  for (int ly = ly0; ly < ly1; ++ly) {
    for (int lx = lx0; lx < lx1; ++lx) {
      const LogicalCell& cell =
          front_.cells[static_cast<std::size_t>(ly * VgaMode13Video::kWidth +
                                                lx)];
      const int sx0 = lx * kScale;
      const int sy0 = ly * kScale;
      if ((cell.flags & LogicalCell::kFlagHdCov) == 0u) {
        for (int dy = 0; dy < kScale; ++dy) {
          std::uint32_t* dst =
              latched_argb_.data() +
              static_cast<std::size_t>((sy0 + dy) * kWidth + sx0);
          dst[0] = 0u;
          dst[1] = 0u;
          dst[2] = 0u;
          dst[3] = 0u;
        }
        continue;
      }

      const std::uint32_t fg_rgb = pal[cell.fg_idx] & 0x00FFFFFFu;
      const std::uint32_t fg_r = (fg_rgb >> 16) & 0xFFu;
      const std::uint32_t fg_g = (fg_rgb >> 8) & 0xFFu;
      const std::uint32_t fg_b = fg_rgb & 0xFFu;

      for (int dy = 0; dy < kScale; ++dy) {
        const std::size_t row_off =
            static_cast<std::size_t>((sy0 + dy) * kWidth + sx0);
        const std::uint16_t* cov_row = front_.cov.data() + row_off;
        std::uint32_t* dst_row = latched_argb_.data() + row_off;
        for (int dx = 0; dx < kScale; ++dx) {
          const std::uint16_t packed = cov_row[dx];
          if (packed == 0u) {
            dst_row[dx] = 0u;
            continue;
          }
          const std::uint32_t fa = packed & 0xFFu;
          const std::uint32_t sa = (packed >> 8) & 0xFFu;
          if (fa == 255u) {
            dst_row[dx] = 0xFF000000u | fg_rgb;
          } else if (fa == 0u) {
            dst_row[dx] = (sa << 24) | sh_rgb;
          } else if (sa == 0u) {
            dst_row[dx] = (fa << 24) | fg_rgb;
          } else {
            // Porter-Duff source-over: fg over shadow -> straight ARGB.
            const std::uint32_t inv_fa = 255u - fa;
            const std::uint32_t s_eff = simd::div255(sa * inv_fa + 127u);
            const std::uint32_t out_a = fa + s_eff;
            const std::uint32_t out_r = (fg_r * fa + sh_r * s_eff) / out_a;
            const std::uint32_t out_g = (fg_g * fa + sh_g * s_eff) / out_a;
            const std::uint32_t out_b = (fg_b * fa + sh_b * s_eff) / out_a;
            dst_row[dx] = (out_a << 24) | (out_r << 16) | (out_g << 8) | out_b;
          }
        }
      }
    }
  }
}

void GlyphLayer4x::sync_and_latch(VgaMode13Video& video) {
  if (!enabled()) {
    if (latched_active_count_ > 0 || latched_hd_active_count_ > 0 ||
        front_.active_tile_count > 0) {
      reset();
      video.clear_all_glyphs();
      video.sync_latched_glyph_tiles();
      video.mark_all_dirty();
    }
    return;
  }

  const bool build_hd = (mode_ == FontScaleMode::Hd4x);
  const auto& pal = video.display_palette_argb();
  const bool pal_changed =
      (video.display_palette_generation() != last_palette_gen_);
  last_palette_gen_ = video.display_palette_generation();

  if (front_.active_tile_count == 0 && latched_active_count_ == 0 &&
      latched_hd_active_count_ == 0) {
    return;
  }

  const std::uint64_t cur_vram_gen = video.vram_generation();
  const bool same_video = (&video == last_video_);
  const bool vram_changed = !same_video || (cur_vram_gen != last_vram_gen_);
  if (!vram_changed && !(build_hd && pal_changed) && !front_.has_dirty &&
      (build_hd || latched_hd_active_count_ == 0)) {
    return;
  }

  const auto& vram = video.latched_vram();
  const auto& vram_tile_gen = video.latched_vram_tile_gen();
  const auto prev_dirty = front_.dirty_tiles;

  auto tile_may_have_changed = [&](int tx, int ty) noexcept -> bool {
    const std::size_t idx = static_cast<std::size_t>(ty * kTilesX + tx);
    return prev_dirty[idx] != 0u ||
           (vram_changed && vram_tile_gen[idx] != last_vram_tile_gen_[idx]);
  };

  std::array<std::uint8_t, kTileCount> changed_tiles{};
  bool any_changed = false;
  bool any_mask_updated = false;
  std::array<std::uint8_t, VgaMode13Video::kTileSize * VgaMode13Video::kTileSize>
      tile_mask{};

  for (int ty = 0; ty < kTilesY; ++ty) {
    const int ly0 = ty * 16;
    const int ly1 = std::min(VgaMode13Video::kHeight, ly0 + 16);
    for (int tx = 0; tx < kTilesX; ++tx) {
      const std::size_t tidx = static_cast<std::size_t>(ty * kTilesX + tx);
      const bool was_active = (latched_active_tiles_[tidx] != 0u);
      const bool was_hd = (latched_hd_tiles_[tidx] != 0u);
      const bool cur_active = (front_.active_tiles[tidx] != 0u);
      if (!was_active && !was_hd && !cur_active) {
        continue;
      }

      const int lx0 = tx * 16;
      const int lx1 = std::min(VgaMode13Video::kWidth, lx0 + 16);

      const bool need_reconcile =
          cur_active &&
          (!same_video || tile_may_have_changed(tx, ty) ||
           (tx > 0 && tile_may_have_changed(tx - 1, ty)) ||
           (tx + 1 < kTilesX && tile_may_have_changed(tx + 1, ty)) ||
           (ty > 0 && tile_may_have_changed(tx, ty - 1)) ||
           (ty + 1 < kTilesY && tile_may_have_changed(tx, ty + 1)) ||
           (tx > 0 && ty > 0 && tile_may_have_changed(tx - 1, ty - 1)) ||
           (tx + 1 < kTilesX && ty > 0 && tile_may_have_changed(tx + 1, ty - 1)) ||
           (tx > 0 && ty + 1 < kTilesY && tile_may_have_changed(tx - 1, ty + 1)) ||
           (tx + 1 < kTilesX && ty + 1 < kTilesY &&
            tile_may_have_changed(tx + 1, ty + 1)));

      bool occluded_any = false;
      bool has_hd_cell = false;
      if (need_reconcile) {
        // Reconcile each active logical cell against actual latched Mode 13h
        // VRAM so overwritten / dismissed dialog text clears immediately without
        // ever leaving lingering shadow ghosts.
        // Pass 1: reconcile foreground/dimmed/RLE primary cells strictly.
        for (int ly = ly0; ly < ly1; ++ly) {
          for (int lx = lx0; lx < lx1; ++lx) {
            const std::size_t cidx =
                static_cast<std::size_t>(ly * VgaMode13Video::kWidth + lx);
            const LogicalCell& cell = front_.cells[cidx];
            if ((cell.flags & LogicalCell::kFlagPrimary) == 0u) {
              continue;
            }
            if (vram[cidx] != cell.expect_primary) {
              clear_logical_cell(front_, lx, ly);
              occluded_any = true;
            }
          }
        }
        // Pass 2: reconcile shadow-only cells strictly against palette index 0
        // AND require at least one surviving parent foreground pixel.
        auto has_live_fg = [&](int cx, int cy) noexcept -> bool {
          if (cx < 0 || cy < 0 || cx >= VgaMode13Video::kWidth ||
              cy >= VgaMode13Video::kHeight) {
            return false;
          }
          const std::size_t idx =
              static_cast<std::size_t>(cy * VgaMode13Video::kWidth + cx);
          const LogicalCell& c = front_.cells[idx];
          return (c.flags & LogicalCell::kFlagPrimary) != 0u &&
                 vram[idx] == c.expect_primary;
        };
        int remaining_cells = 0;
        for (int ly = ly0; ly < ly1; ++ly) {
          for (int lx = lx0; lx < lx1; ++lx) {
            const std::size_t cidx =
                static_cast<std::size_t>(ly * VgaMode13Video::kWidth + lx);
            const LogicalCell& cell = front_.cells[cidx];
            if (cell.flags == 0u) {
              continue;
            }
            if ((cell.flags & LogicalCell::kFlagPrimary) == 0u) {
              bool parent_ok = false;
              if ((cell.flags & LogicalCell::kFlagShadow) != 0u &&
                  vram[cidx] == 0u) {
                parent_ok = has_live_fg(lx - 1, ly) ||
                            has_live_fg(lx, ly - 1) ||
                            has_live_fg(lx - 1, ly - 1);
                if (!parent_ok &&
                    (cell.flags & LogicalCell::kFlagAnyNeighborShadow) != 0u) {
                  parent_ok = has_live_fg(lx + 1, ly) ||
                              has_live_fg(lx, ly + 1) ||
                              has_live_fg(lx + 1, ly + 1) ||
                              has_live_fg(lx + 1, ly - 1) ||
                              has_live_fg(lx - 1, ly + 1);
                }
              }
              if (!parent_ok) {
                clear_logical_cell(front_, lx, ly);
                occluded_any = true;
                continue;
              }
            }
            if ((cell.flags & LogicalCell::kFlagHdCov) != 0u) {
              has_hd_cell = true;
            }
            ++remaining_cells;
          }
        }
        if (remaining_cells == 0) {
          front_.active_tiles[tidx] = 0u;
          front_.active_tile_count = std::max(0, front_.active_tile_count - 1);
          occluded_any = true;
        }
      } else if (cur_active) {
        has_hd_cell = was_hd;
      }

      const bool now_active = (front_.active_tiles[tidx] != 0u);
      const bool now_hd = build_hd && now_active && has_hd_cell;
      const bool mask_dirty = front_.dirty_tiles[tidx] != 0u || occluded_any ||
                              (was_active != now_active) || !same_video;
      const bool hd_dirty =
          (build_hd &&
           (mask_dirty || (pal_changed && now_hd) || (was_hd != now_hd))) ||
          (!build_hd && was_hd);

      if (mask_dirty) {
        tile_mask.fill(0u);
        if (now_active) {
          for (int ly = ly0; ly < ly1; ++ly) {
            const std::size_t mrow = static_cast<std::size_t>((ly - ly0) * 16);
            const std::size_t crow =
                static_cast<std::size_t>(ly * VgaMode13Video::kWidth);
            for (int lx = lx0; lx < lx1; ++lx) {
              if (front_.cells[crow + static_cast<std::size_t>(lx)].flags != 0u) {
                tile_mask[mrow + static_cast<std::size_t>(lx - lx0)] = 1u;
              }
            }
          }
        }
        video.set_glyph_tile_mask(tx, ty, tile_mask, now_active);
        any_mask_updated = true;
      }

      if (hd_dirty) {
        if (now_hd) {
          rebuild_tile_argb(tx, ty, pal);
        } else if (!latched_argb_.empty()) {
          const int sx0 = lx0 * kScale;
          const int sy0 = ly0 * kScale;
          const int sy1 = ly1 * kScale;
          const std::size_t span =
              static_cast<std::size_t>((lx1 - lx0) * kScale);
          for (int sy = sy0; sy < sy1; ++sy) {
            std::memset(latched_argb_.data() +
                            static_cast<std::size_t>(sy * kWidth + sx0),
                        0, span * sizeof(std::uint32_t));
          }
        }
      }

      if (mask_dirty || hd_dirty) {
        front_.dirty_tiles[tidx] = 0u;
        latched_active_tiles_[tidx] = now_active ? 1u : 0u;
        latched_hd_tiles_[tidx] = now_hd ? 1u : 0u;
        changed_tiles[tidx] = 1u;
        any_changed = true;
      }
    }
  }

  last_video_ = &video;
  last_vram_gen_ = cur_vram_gen;
  last_vram_tile_gen_ = vram_tile_gen;
  front_.has_dirty = false;

  if (any_mask_updated) {
    video.sync_latched_glyph_tiles();
  }

  if (any_changed) {
    ++latched_gen_;
    int count = 0;
    int hd_count = 0;
    for (std::size_t i = 0; i < kTileCount; ++i) {
      if (changed_tiles[i] != 0u) {
        latched_tile_gen_[i] = latched_gen_;
      }
      if (latched_active_tiles_[i] != 0u) {
        ++count;
      }
      if (latched_hd_tiles_[i] != 0u) {
        ++hd_count;
      }
    }
    latched_active_count_ = count;
    latched_hd_active_count_ = hd_count;
    video.mark_upscale_tiles_dirty(changed_tiles);
  }
}

}  // namespace pal
