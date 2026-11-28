#include "glyph_layer.h"

#include <algorithm>
#include <cstring>

namespace pal {
namespace {

// 2x Scale2x/EPX corner-smoothing step on a binary mask (0 or 255).
void upscale_binary_2x(const std::uint8_t* src, int sw, int sh,
                       std::uint8_t* dst) {
  const int dw = sw * 2;
  auto at = [&](int x, int y) -> std::uint8_t {
    if (x < 0 || x >= sw || y < 0 || y >= sh) {
      return 0u;
    }
    return src[static_cast<std::size_t>(y * sw + x)];
  };

  for (int y = 0; y < sh; ++y) {
    for (int x = 0; x < sw; ++x) {
      const std::uint8_t P = at(x, y);
      const std::uint8_t A = at(x, y - 1);
      const std::uint8_t B = at(x + 1, y);
      const std::uint8_t C = at(x - 1, y);
      const std::uint8_t D = at(x, y + 1);

      std::uint8_t e0 = P;
      std::uint8_t e1 = P;
      std::uint8_t e2 = P;
      std::uint8_t e3 = P;

      if (C == A && C != D && A != B) e0 = A;
      if (A == B && A != C && B != D) e1 = B;
      if (D == C && D != B && C != A) e2 = C;
      if (B == D && B != A && D != C) e3 = D;

      const int dy = y * 2;
      const int dx = x * 2;
      dst[static_cast<std::size_t>(dy * dw + dx)] = e0;
      dst[static_cast<std::size_t>(dy * dw + dx + 1)] = e1;
      dst[static_cast<std::size_t>((dy + 1) * dw + dx)] = e2;
      dst[static_cast<std::size_t>((dy + 1) * dw + dx + 1)] = e3;
    }
  }
}

// Mild 3x3 edge anti-aliasing preserving 100% solid interior strokes while
// softening 45-degree diagonal stair-steps in 4x Big5 calligraphy.
void smooth_mask_4x(const std::uint8_t* src, int w, int h, std::uint8_t* dst) {
  auto at = [&](int x, int y) -> int {
    if (x < 0 || x >= w || y < 0 || y >= h) {
      return 0;
    }
    return src[static_cast<std::size_t>(y * w + x)];
  };
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      const int c = at(x, y);
      const int card = at(x - 1, y) + at(x + 1, y) + at(x, y - 1) + at(x, y + 1);
      const int diag = at(x - 1, y - 1) + at(x + 1, y - 1) + at(x - 1, y + 1) +
                       at(x + 1, y + 1);
      // 16-tap tent kernel weighted toward center (8*c + 2*card/4? = 8+8+4=20)
      int v = (c * 10 + card * 2 + diag) / 22;
      // Preserve crisp stroke cores (push >210 to 255, suppress <24 to 0)
      if (c == 255 && card >= 510) {
        v = 255;
      } else if (v < 24) {
        v = 0;
      } else if (v > 235) {
        v = 255;
      }
      dst[static_cast<std::size_t>(y * w + x)] =
          static_cast<std::uint8_t>(std::clamp(v, 0, 255));
    }
  }
}

}  // namespace

GlyphLayer4x::Canvas::Canvas()
    : cov(static_cast<std::size_t>(kWidth) * static_cast<std::size_t>(kHeight),
          0u) {}

void GlyphLayer4x::Canvas::clear() {
  cells.fill(LogicalCell{});
  std::fill(cov.begin(), cov.end(), 0u);
  active_tiles.fill(0u);
  dirty_tiles.fill(1u);
  active_tile_count = 0;
}

GlyphLayer4x::GlyphLayer4x()
    : latched_argb_(static_cast<std::size_t>(kWidth) *
                        static_cast<std::size_t>(kHeight),
                    0u) {
  front_.seg = 0xA000u;
  back_.seg = 0x0000u;
}

void GlyphLayer4x::reset() {
  front_.clear();
  back_.clear();
  back_.seg = 0x0000u;
  std::fill(latched_argb_.begin(), latched_argb_.end(), 0u);
  latched_active_tiles_.fill(0u);
  ++latched_gen_;
  latched_tile_gen_.fill(latched_gen_);
  latched_active_count_ = 0;
  last_palette_gen_ = 0u;
}

void GlyphLayer4x::clear_logical_cell(Canvas& dst, int lx, int ly) noexcept {
  const std::size_t cidx =
      static_cast<std::size_t>(ly * VgaMode13Video::kWidth + lx);
  dst.cells[cidx] = LogicalCell{};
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
                                   const std::uint8_t* bits_1x,
                                   std::uint8_t fg_color, bool with_shadow,
                                   std::uint8_t style_mode,
                                   VgaMode13Video* mark_video) {
  if (bw <= 0 || bh <= 0 || bw > 16 || bh > 16) {
    return;
  }
  const std::uint8_t style = static_cast<std::uint8_t>(style_mode & 0x07u);
  if (style == 2u) {
    // PAL style 2 is a translucent background-darkening mask, not solid text.
    return;
  }
  const bool has_gradient = (style == 1u || style == 5u);
  const bool eff_shadow = with_shadow && (style != 3u);

  // Pad by 1px border so EPX/Scale2x sees clean 0 boundaries.
  const int pw = bw + 2;
  const int ph = bh + 2;
  std::array<std::uint8_t, 18 * 18> pad1{};
  for (int row = 0; row < bh; ++row) {
    for (int col = 0; col < bw; ++col) {
      pad1[static_cast<std::size_t>((row + 1) * pw + (col + 1))] =
          bits_1x[static_cast<std::size_t>(row * bw + col)] ? 255u : 0u;
    }
  }

  const int w2 = pw * 2;
  const int h2 = ph * 2;
  std::array<std::uint8_t, 36 * 36> mask2{};
  upscale_binary_2x(pad1.data(), pw, ph, mask2.data());

  const int w4 = w2 * 2;
  const int h4 = h2 * 2;
  std::array<std::uint8_t, 72 * 72> mask4_raw{};
  upscale_binary_2x(mask2.data(), w2, h2, mask4_raw.data());

  std::array<std::uint8_t, 72 * 72> mask4{};
  smooth_mask_4x(mask4_raw.data(), w4, h4, mask4.data());

  // Drop shadow extends 1 logical pixel (+1, +1) down-right when enabled.
  const int eff_w = eff_shadow ? (bw + 1) : bw;
  const int eff_h = eff_shadow ? (bh + 1) : bh;

  auto bit_at = [&](int c, int r) -> bool {
    return c >= 0 && c < bw && r >= 0 && r < bh &&
           bits_1x[static_cast<std::size_t>(r * bw + c)] != 0u;
  };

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
      const bool preserve_shadow = (cell.flags == LogicalCell::kFlagShadow);
      cell.flags = static_cast<std::uint8_t>(
          (has_fg_1x ? LogicalCell::kFlagPrimary : 0u) |
          ((has_sh_1x || preserve_shadow) ? LogicalCell::kFlagShadow : 0u));
      cell.fg_idx = row_fg;
      cell.expect_primary = has_fg_1x ? row_fg : 0u;

      const int sx_base = lx * kScale;
      const int sy_base = ly * kScale;
      for (int sub_y = 0; sub_y < kScale; ++sub_y) {
        for (int sub_x = 0; sub_x < kScale; ++sub_x) {
          // Account for 1px (=4 subpixel) padding in mask4.
          const int mx = (lx_rel + 1) * kScale + sub_x;
          const int my = (ly_rel + 1) * kScale + sub_y;
          std::uint8_t fg_a = 0u;
          if (mx >= 0 && mx < w4 && my >= 0 && my < h4) {
            fg_a = mask4[static_cast<std::size_t>(my * w4 + mx)];
          }

          std::uint8_t sh_a = 0u;
          if (eff_shadow) {
            // 3-subpixel offset gives a crisp, balanced high-DPI drop shadow.
            const int smx = mx - 3;
            const int smy = my - 3;
            if (smx >= 0 && smx < w4 && smy >= 0 && smy < h4) {
              sh_a = static_cast<std::uint8_t>(
                  (static_cast<unsigned>(
                       mask4[static_cast<std::size_t>(smy * w4 + smx)]) *
                   195u) /
                  255u);
            }
          }

          const std::size_t cov_idx =
              static_cast<std::size_t>((sy_base + sub_y) * kWidth +
                                       (sx_base + sub_x));
          const std::uint8_t old_sh =
              static_cast<std::uint8_t>((dst.cov[cov_idx] >> 8) & 0xFFu);
          const std::uint8_t new_fg = fg_a;
          const std::uint8_t new_sh =
              preserve_shadow ? std::max(old_sh, sh_a) : sh_a;
          dst.cov[cov_idx] = static_cast<std::uint16_t>(
              new_fg | (static_cast<std::uint16_t>(new_sh) << 8));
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
      if (mark_video != nullptr && mark_video->live_glyph_tiles()[tidx] == 0u) {
        mark_video->mark_glyph_rect(tx * 16, ty * 16, 16, 16);
      }
    }
  }
}

void GlyphLayer4x::on_big5_glyph_15x15(int x, int y,
                                       std::span<const std::uint8_t> bitmap_30b,
                                       std::uint8_t fg_color, bool with_shadow,
                                       std::uint8_t style_mode,
                                       std::uint16_t dst_seg,
                                       VgaMode13Video& video) {
  if (!enabled_ || bitmap_30b.size() < 30u) {
    return;
  }
  std::array<std::uint8_t, 15 * 15> bits{};
  for (int row = 0; row < 15; ++row) {
    const std::uint16_t word =
        (static_cast<std::uint16_t>(bitmap_30b[static_cast<std::size_t>(row * 2)])
         << 8) |
        static_cast<std::uint16_t>(
            bitmap_30b[static_cast<std::size_t>(row * 2 + 1)]);
    for (int col = 0; col < 15; ++col) {
      bits[static_cast<std::size_t>(row * 15 + col)] =
          ((word >> (15 - col)) & 1u) ? 1u : 0u;
    }
  }

  if (dst_seg == 0xA000u) {
    stamp_bitmap_4x(front_, x, y, 15, 15, bits.data(), fg_color, with_shadow,
                    style_mode, &video);
  } else {
    if (back_.seg != dst_seg) {
      back_.clear();
      back_.seg = dst_seg;
    }
    stamp_bitmap_4x(back_, x, y, 15, 15, bits.data(), fg_color, with_shadow,
                    style_mode);
  }
}

void GlyphLayer4x::on_ascii_glyph_8x15(int x, int y,
                                       std::span<const std::uint8_t> bitmap_15b,
                                       std::uint8_t fg_color, bool with_shadow,
                                       std::uint16_t dst_seg,
                                       VgaMode13Video& video) {
  if (!enabled_ || bitmap_15b.size() < 15u) {
    return;
  }
  std::array<std::uint8_t, 8 * 15> bits{};
  for (int row = 0; row < 15; ++row) {
    const std::uint8_t byte = bitmap_15b[static_cast<std::size_t>(row)];
    for (int col = 0; col < 8; ++col) {
      bits[static_cast<std::size_t>(row * 8 + col)] =
          ((byte >> (7 - col)) & 1u) ? 1u : 0u;
    }
  }

  if (dst_seg == 0xA000u) {
    stamp_bitmap_4x(front_, x, y, 8, 15, bits.data(), fg_color, with_shadow, 0u,
                    &video);
  } else {
    if (back_.seg != dst_seg) {
      back_.clear();
      back_.seg = dst_seg;
    }
    stamp_bitmap_4x(back_, x, y, 8, 15, bits.data(), fg_color, with_shadow, 0u);
  }
}

void GlyphLayer4x::promote_offscreen_to_front(std::uint16_t src_seg,
                                              VgaMode13Video& video) {
  if (!enabled_ || back_.seg != src_seg || back_.active_tile_count == 0) {
    return;
  }
  front_.cells = back_.cells;
  front_.cov = back_.cov;
  front_.active_tiles = back_.active_tiles;
  front_.dirty_tiles.fill(1u);
  front_.active_tile_count = back_.active_tile_count;
  video.clear_all_glyphs();
  for (int ty = 0; ty < kTilesY; ++ty) {
    for (int tx = 0; tx < kTilesX; ++tx) {
      if (front_.active_tiles[static_cast<std::size_t>(ty * kTilesX + tx)] !=
          0u) {
        video.mark_glyph_rect(tx * 16, ty * 16, 16, 16);
      }
    }
  }
}

void GlyphLayer4x::clear_offscreen(std::uint16_t seg) {
  if (back_.seg == seg) {
    back_.clear();
  }
}

void GlyphLayer4x::rebuild_tile_argb(int tx, int ty,
                                     const std::array<std::uint32_t, 256>& pal) {
  const int lx0 = tx * 16;
  const int ly0 = ty * 16;
  const int lx1 = std::min(VgaMode13Video::kWidth, lx0 + 16);
  const int ly1 = std::min(VgaMode13Video::kHeight, ly0 + 16);

  for (int ly = ly0; ly < ly1; ++ly) {
    for (int lx = lx0; lx < lx1; ++lx) {
      const LogicalCell& cell =
          front_.cells[static_cast<std::size_t>(ly * VgaMode13Video::kWidth +
                                                lx)];
      const int sx0 = lx * kScale;
      const int sy0 = ly * kScale;
      if (cell.flags == 0u) {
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
      // Soft dark shadow derived from black so fade-to-black stays consistent.
      const std::uint32_t sh_rgb = pal[0] & 0x00FFFFFFu;
      const std::uint32_t sh_r = (sh_rgb >> 16) & 0xFFu;
      const std::uint32_t sh_g = (sh_rgb >> 8) & 0xFFu;
      const std::uint32_t sh_b = sh_rgb & 0xFFu;

      for (int dy = 0; dy < kScale; ++dy) {
        const std::size_t row_off =
            static_cast<std::size_t>((sy0 + dy) * kWidth + sx0);
        const std::uint16_t* cov_row = front_.cov.data() + row_off;
        std::uint32_t* dst_row = latched_argb_.data() + row_off;
        for (int dx = 0; dx < kScale; ++dx) {
          const std::uint16_t packed = cov_row[dx];
          const std::uint32_t fa = packed & 0xFFu;
          const std::uint32_t sa = (packed >> 8) & 0xFFu;
          if (fa == 0u && sa == 0u) {
            dst_row[dx] = 0u;
            continue;
          }
          // Porter-Duff source-over: fg over shadow -> straight ARGB.
          const std::uint32_t inv_fa = 255u - fa;
          const std::uint32_t out_a = fa + ((sa * inv_fa + 127u) / 255u);
          if (out_a == 0u) {
            dst_row[dx] = 0u;
            continue;
          }
          const std::uint32_t s_eff = (sa * inv_fa + 127u) / 255u;
          const std::uint32_t out_r = (fg_r * fa + sh_r * s_eff) / out_a;
          const std::uint32_t out_g = (fg_g * fa + sh_g * s_eff) / out_a;
          const std::uint32_t out_b = (fg_b * fa + sh_b * s_eff) / out_a;
          dst_row[dx] = (out_a << 24) | (out_r << 16) | (out_g << 8) | out_b;
        }
      }
    }
  }
}

void GlyphLayer4x::sync_and_latch(VgaMode13Video& video) {
  if (!enabled_) {
    if (latched_active_count_ > 0 || front_.active_tile_count > 0) {
      reset();
      video.clear_all_glyphs();
      video.sync_latched_glyph_tiles();
      video.mark_all_dirty();
    }
    return;
  }

  const auto& vram = video.latched_vram();
  const auto& pal = video.latched_palette_argb();
  const bool pal_changed = (video.palette_generation() != last_palette_gen_);
  last_palette_gen_ = video.palette_generation();

  if (front_.active_tile_count == 0 && latched_active_count_ == 0) {
    return;
  }

  std::array<std::uint8_t, kTileCount> changed_tiles{};
  bool any_changed = false;
  bool cleared_any_tile = false;

  for (int ty = 0; ty < kTilesY; ++ty) {
    const int ly0 = ty * 16;
    const int ly1 = std::min(VgaMode13Video::kHeight, ly0 + 16);
    for (int tx = 0; tx < kTilesX; ++tx) {
      const std::size_t tidx = static_cast<std::size_t>(ty * kTilesX + tx);
      const bool was_active = (latched_active_tiles_[tidx] != 0u);
      const bool cur_active = (front_.active_tiles[tidx] != 0u);
      if (!was_active && !cur_active) {
        continue;
      }

      const int lx0 = tx * 16;
      const int lx1 = std::min(VgaMode13Video::kWidth, lx0 + 16);

      // Reconcile each active logical cell against actual latched Mode 13h
      // VRAM so overwritten / dismissed dialog text clears immediately without
      // ever leaving lingering shadow ghosts.
      // Pass 1: reconcile foreground cells strictly against expected index.
      int remaining_cells = 0;
      bool occluded_any = false;
      if (cur_active) {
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
        // AND require at least one surviving parent foreground pixel at
        // (lx-1, ly), (lx, ly-1), or (lx-1, ly-1).
        auto has_live_fg = [&](int cx, int cy) -> bool {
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
        for (int ly = ly0; ly < ly1; ++ly) {
          for (int lx = lx0; lx < lx1; ++lx) {
            const std::size_t cidx =
                static_cast<std::size_t>(ly * VgaMode13Video::kWidth + lx);
            const LogicalCell& cell = front_.cells[cidx];
            if (cell.flags == 0u) {
              continue;
            }
            if ((cell.flags & LogicalCell::kFlagPrimary) == 0u) {
              const bool shadow_ok =
                  ((cell.flags & LogicalCell::kFlagShadow) != 0u) &&
                  (vram[cidx] == 0u) &&
                  (has_live_fg(lx - 1, ly) || has_live_fg(lx, ly - 1) ||
                   has_live_fg(lx - 1, ly - 1));
              if (!shadow_ok) {
                clear_logical_cell(front_, lx, ly);
                occluded_any = true;
                continue;
              }
            }
            ++remaining_cells;
          }
        }
        if (remaining_cells == 0) {
          front_.active_tiles[tidx] = 0u;
          front_.active_tile_count = std::max(0, front_.active_tile_count - 1);
          video.clear_glyph_rect(lx0, ly0, 16, 16);
          cleared_any_tile = true;
          occluded_any = true;
        }
      }

      const bool now_active = (front_.active_tiles[tidx] != 0u);
      const bool needs_rebuild = front_.dirty_tiles[tidx] != 0u ||
                                 occluded_any || (pal_changed && now_active) ||
                                 (was_active != now_active);
      if (needs_rebuild) {
        rebuild_tile_argb(tx, ty, pal);
        front_.dirty_tiles[tidx] = 0u;
        latched_active_tiles_[tidx] = now_active ? 1u : 0u;
        changed_tiles[tidx] = 1u;
        any_changed = true;
      }
    }
  }

  if (cleared_any_tile) {
    video.sync_latched_glyph_tiles();
  }

  if (any_changed) {
    ++latched_gen_;
    int count = 0;
    for (std::size_t i = 0; i < kTileCount; ++i) {
      if (changed_tiles[i] != 0u) {
        latched_tile_gen_[i] = latched_gen_;
      }
      if (latched_active_tiles_[i] != 0u) {
        ++count;
      }
    }
    latched_active_count_ = count;
    video.mark_upscale_tiles_dirty(changed_tiles);
  }
}

}  // namespace pal
