#include "upscaler.h"

#include <algorithm>
#include <cstring>
#include <utility>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

#include "util/string_util.h"
#include "util/thread_pool.h"

namespace pal {
namespace {

constexpr int kMinPoolRowGrain = 8;
constexpr int kHaloPx = 2;

constexpr std::uint32_t blend50(std::uint32_t a, std::uint32_t b) noexcept {
  return 0xFF000000u |
         ((((a ^ b) & 0x00FEFEFEu) >> 1) + (a & b & 0x00FFFFFFu));
}

constexpr std::uint32_t blend75(std::uint32_t primary,
                                std::uint32_t secondary) noexcept {
  return blend50(primary, blend50(primary, secondary));
}

constexpr bool is_checkerboard_dither(std::uint8_t a, std::uint8_t b,
                                      std::uint8_t c, std::uint8_t d,
                                      std::uint8_t e, std::uint8_t f,
                                      std::uint8_t g, std::uint8_t h,
                                      std::uint8_t i) noexcept {
  return (e == a && b == d && e != b) || (e == c && b == f && e != b) ||
         (e == g && d == h && e != d) || (e == i && f == h && e != f);
}

inline std::uint8_t sample_clamped(const std::uint8_t* src, int x, int y,
                                   int max_w, int max_h) noexcept {
  const int cx = std::clamp(x, 0, max_w - 1);
  const int cy = std::clamp(y, 0, max_h - 1);
  return src[cy * VgaMode13Video::kWidth + cx];
}

template <bool kIs4x>
inline void emit_solid_px(std::uint32_t* canvas, int out_w, int x, int y,
                          std::uint32_t pe) noexcept {
  if constexpr (!kIs4x) {
    std::uint32_t* const d0 = canvas + (y * 2) * out_w + x * 2;
    std::uint32_t* const d1 = d0 + out_w;
    d0[0] = pe;
    d0[1] = pe;
    d1[0] = pe;
    d1[1] = pe;
  } else {
    std::uint32_t* const base = canvas + (y * 4) * out_w + x * 4;
#if defined(__SSE2__)
    const __m128i v = _mm_set1_epi32(static_cast<int>(pe));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(base), v);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(base + out_w), v);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(base + out_w * 2), v);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(base + out_w * 3), v);
#else
    for (int ry = 0; ry < 4; ++ry) {
      std::uint32_t* const row = base + ry * out_w;
      row[0] = pe;
      row[1] = pe;
      row[2] = pe;
      row[3] = pe;
    }
#endif
  }
}

template <bool kIs4x>
inline void solve_xbr_pixel(
    int x, int y, std::uint8_t e, std::uint32_t pe, std::uint8_t a1,
    std::uint8_t b1, std::uint8_t c1, std::uint8_t a0, std::uint8_t a,
    std::uint8_t b, std::uint8_t c, std::uint8_t c4, std::uint8_t d0,
    std::uint8_t d_px, std::uint8_t f, std::uint8_t f4, std::uint8_t g0,
    std::uint8_t g, std::uint8_t h, std::uint8_t i, std::uint8_t i4,
    std::uint8_t g5, std::uint8_t h5, std::uint8_t i5,
    const std::array<std::uint32_t, 256>& pal, const int* dist,
    std::uint32_t* canvas, int out_w) noexcept {
  const auto d = [dist](std::uint8_t p, std::uint8_t q) noexcept -> int {
    return dist[(static_cast<std::size_t>(p) << 8) | q];
  };

  const int de_a = d(e, a);
  const int de_c = d(e, c);
  const int de_g = d(e, g);
  const int de_i = d(e, i);

  auto xbr_corner = [&](int de_diag, int de_opp_v, int de_opp_h,
                        std::uint8_t p_h, std::uint8_t p_v,
                        std::uint8_t p_opp_v, std::uint8_t p_opp_h,
                        std::uint8_t p_far_h1, std::uint8_t p_far_h2,
                        std::uint8_t p_far_v1, std::uint8_t p_far_v2,
                        int& out_d_h_oppv, int& out_d_v_opph,
                        std::uint32_t& out_color) noexcept -> bool {
    if (e == p_h && e == p_v) {
      return false;
    }
    const int d_h_oppv = d(p_h, p_opp_v);
    const int d_v_opph = d(p_v, p_opp_h);
    const int wd1 = de_diag + de_opp_v + de_opp_h + d(p_far_v2, p_h) +
                    d(p_far_h2, p_v) + 4 * d(p_v, p_h);
    const int wd2 = d(p_v, p_far_v1) + d_v_opph + d(p_h, p_far_h1) + d_h_oppv +
                    4 * de_diag;
    if (wd1 < wd2) {
      const std::uint8_t cand = (d(e, p_h) <= d(e, p_v)) ? p_h : p_v;
      if (cand != e) {
        out_color = pal[cand];
        out_d_h_oppv = d_h_oppv;
        out_d_v_opph = d_v_opph;
        return true;
      }
    }
    return false;
  };

  std::uint32_t col_br = pe, col_bl = pe, col_tr = pe, col_tl = pe;
  int fg_tl = 0, hc_tl = 0;
  int fg_tr = 0, hc_tr = 0;
  int fg_bl = 0, hc_bl = 0;
  int dummy_a = 0, dummy_b = 0;

  const bool ed_br = xbr_corner(de_i, de_c, de_g, f, h, c, g, i4, f4, i5, h5,
                                dummy_a, dummy_b, col_br);
  const bool ed_bl = xbr_corner(de_g, de_a, de_i, d_px, h, a, i, g0, d0, g5, h5,
                                fg_bl, hc_bl, col_bl);
  const bool ed_tr = xbr_corner(de_c, de_i, de_a, f, b, i, a, c4, f4, c1, b1,
                                fg_tr, hc_tr, col_tr);
  const bool ed_tl = xbr_corner(de_a, de_g, de_c, d_px, b, g, c, a0, d0, a1, b1,
                                fg_tl, hc_tl, col_tl);

  if (!ed_tl && !ed_tr && !ed_bl && !ed_br) {
    emit_solid_px<kIs4x>(canvas, out_w, x, y, pe);
    return;
  }

  if constexpr (!kIs4x) {
    std::uint32_t* const out0 = canvas + (y * 2) * out_w + x * 2;
    std::uint32_t* const out1 = out0 + out_w;
    out0[0] = ed_tl ? blend50(pe, col_tl) : pe;
    out0[1] = ed_tr ? blend50(pe, col_tr) : pe;
    out1[0] = ed_bl ? blend50(pe, col_bl) : pe;
    out1[1] = ed_br ? blend50(pe, col_br) : pe;
  } else {
    std::uint32_t block[4][4] = {
        {pe, pe, pe, pe},
        {pe, pe, pe, pe},
        {pe, pe, pe, pe},
        {pe, pe, pe, pe},
    };

    auto fill_4x_corner = [&](bool active, std::uint32_t cc, int fg, int hc,
                              std::uint8_t p_adj_h, std::uint8_t p_adj_v,
                              int r_outer, int c_outer, int r_step,
                              int c_step) noexcept {
      if (!active) {
        return;
      }
      const bool steep_v = (2 * fg <= hc) && (e != p_adj_v) &&
                           (d_px != p_adj_v || f != p_adj_v);
      const bool steep_h = (2 * hc <= fg) && (e != p_adj_h);

      block[r_outer][c_outer] = cc;
      if (steep_v && steep_h) {
        block[r_outer + r_step][c_outer] = blend75(cc, pe);
        block[r_outer][c_outer + c_step] = blend75(cc, pe);
        block[r_outer + r_step][c_outer + c_step] = blend50(cc, pe);
      } else if (steep_v) {
        block[r_outer + r_step][c_outer] = cc;
        block[r_outer][c_outer + c_step] = blend50(cc, pe);
        block[r_outer + r_step * 2][c_outer] = blend50(cc, pe);
      } else if (steep_h) {
        block[r_outer][c_outer + c_step] = cc;
        block[r_outer + r_step][c_outer] = blend50(cc, pe);
        block[r_outer][c_outer + c_step * 2] = blend50(cc, pe);
      } else {
        block[r_outer + r_step][c_outer] = blend50(cc, pe);
        block[r_outer][c_outer + c_step] = blend50(cc, pe);
      }
    };

    fill_4x_corner(ed_tl, col_tl, fg_tl, hc_tl, c, g, 0, 0, 1, 1);
    fill_4x_corner(ed_tr, col_tr, fg_tr, hc_tr, a, i, 0, 3, 1, -1);
    fill_4x_corner(ed_bl, col_bl, fg_bl, hc_bl, i, a, 3, 0, -1, 1);
    // Preserve exact br argument order (p_adj_h = c, p_adj_v = g) for GLSL parity.
    if (ed_br) {
      fill_4x_corner(true, col_br, d(f, g), d(h, c), c, g, 3, 3, -1, -1);
    }

    std::uint32_t* const base = canvas + (y * 4) * out_w + x * 4;
    for (int ry = 0; ry < 4; ++ry) {
      std::memcpy(base + ry * out_w, block[ry], 4 * sizeof(std::uint32_t));
    }
  }
}

template <bool kIs4x>
inline void solve_interior_px(
    int x, int y, const std::uint8_t* rm2, const std::uint8_t* rm1,
    const std::uint8_t* r0, const std::uint8_t* rp1, const std::uint8_t* rp2,
    const std::array<std::uint32_t, 256>& pal, const int* dist,
    std::uint32_t* canvas, int out_w) noexcept {
  const std::uint8_t e = r0[x];
  solve_xbr_pixel<kIs4x>(x, y, e, pal[e], rm2[x - 1], rm2[x], rm2[x + 1],
                         rm1[x - 2], rm1[x - 1], rm1[x], rm1[x + 1], rm1[x + 2],
                         r0[x - 2], r0[x - 1], r0[x + 1], r0[x + 2], rp1[x - 2],
                         rp1[x - 1], rp1[x], rp1[x + 1], rp1[x + 2], rp2[x - 1],
                         rp2[x], rp2[x + 1], pal, dist, canvas, out_w);
}

template <bool kIs4x>
inline void solve_border_px(
    int x, int y, int W, int H, const std::uint8_t* src,
    const std::array<std::uint32_t, 256>& pal, const int* dist,
    std::uint32_t* canvas, int out_w) noexcept {
  const std::uint8_t e = src[y * VgaMode13Video::kWidth + x];
  const std::uint32_t pe = pal[e];
  const std::uint8_t a = sample_clamped(src, x - 1, y - 1, W, H);
  const std::uint8_t b = sample_clamped(src, x, y - 1, W, H);
  const std::uint8_t c = sample_clamped(src, x + 1, y - 1, W, H);
  const std::uint8_t d_px = sample_clamped(src, x - 1, y, W, H);
  const std::uint8_t f = sample_clamped(src, x + 1, y, W, H);
  const std::uint8_t g = sample_clamped(src, x - 1, y + 1, W, H);
  const std::uint8_t h = sample_clamped(src, x, y + 1, W, H);
  const std::uint8_t i = sample_clamped(src, x + 1, y + 1, W, H);
  if ((a == e && b == e && c == e && d_px == e && f == e && g == e && h == e &&
       i == e) ||
      is_checkerboard_dither(a, b, c, d_px, e, f, g, h, i)) {
    emit_solid_px<kIs4x>(canvas, out_w, x, y, pe);
    return;
  }
  solve_xbr_pixel<kIs4x>(
      x, y, e, pe, sample_clamped(src, x - 1, y - 2, W, H),
      sample_clamped(src, x, y - 2, W, H),
      sample_clamped(src, x + 1, y - 2, W, H),
      sample_clamped(src, x - 2, y - 1, W, H), a, b, c,
      sample_clamped(src, x + 2, y - 1, W, H),
      sample_clamped(src, x - 2, y, W, H), d_px, f,
      sample_clamped(src, x + 2, y, W, H),
      sample_clamped(src, x - 2, y + 1, W, H), g, h, i,
      sample_clamped(src, x + 2, y + 1, W, H),
      sample_clamped(src, x - 1, y + 2, W, H),
      sample_clamped(src, x, y + 2, W, H),
      sample_clamped(src, x + 1, y + 2, W, H), pal, dist, canvas, out_w);
}

template <bool kIs4x>
inline void solve_masked_px(
    int x, int y, int W, int H, const std::uint8_t* src,
    const std::uint8_t* glyph_mask, const std::array<std::uint32_t, 256>& pal,
    const int* dist, std::uint32_t* canvas, int out_w) noexcept {
  constexpr int kStride = VgaMode13Video::kWidth;
  const std::size_t center =
      static_cast<std::size_t>(y) * kStride + static_cast<std::size_t>(x);
  const std::uint8_t e = src[center];
  const std::uint32_t pe = pal[e];
  if (glyph_mask[center] != 0u) {
    emit_solid_px<kIs4x>(canvas, out_w, x, y, pe);
    return;
  }
  auto sample_bg = [&](int nx, int ny) noexcept -> std::uint8_t {
    const int cx = std::clamp(nx, 0, W - 1);
    const int cy = std::clamp(ny, 0, H - 1);
    const std::size_t off =
        static_cast<std::size_t>(cy) * kStride + static_cast<std::size_t>(cx);
    return (glyph_mask[off] != 0u) ? e : src[off];
  };
  const std::uint8_t a = sample_bg(x - 1, y - 1);
  const std::uint8_t b = sample_bg(x, y - 1);
  const std::uint8_t c = sample_bg(x + 1, y - 1);
  const std::uint8_t d_px = sample_bg(x - 1, y);
  const std::uint8_t f = sample_bg(x + 1, y);
  const std::uint8_t g = sample_bg(x - 1, y + 1);
  const std::uint8_t h = sample_bg(x, y + 1);
  const std::uint8_t i = sample_bg(x + 1, y + 1);
  if ((a == e && b == e && c == e && d_px == e && f == e && g == e && h == e &&
       i == e) ||
      is_checkerboard_dither(a, b, c, d_px, e, f, g, h, i)) {
    emit_solid_px<kIs4x>(canvas, out_w, x, y, pe);
    return;
  }
  solve_xbr_pixel<kIs4x>(
      x, y, e, pe, sample_bg(x - 1, y - 2), sample_bg(x, y - 2),
      sample_bg(x + 1, y - 2), sample_bg(x - 2, y - 1), a, b, c,
      sample_bg(x + 2, y - 1), sample_bg(x - 2, y), d_px, f,
      sample_bg(x + 2, y), sample_bg(x - 2, y + 1), g, h, i,
      sample_bg(x + 2, y + 1), sample_bg(x - 1, y + 2), sample_bg(x, y + 2),
      sample_bg(x + 1, y + 2), pal, dist, canvas, out_w);
}

}  // namespace

UpscaleDirtyRect normalize_dirty_rects(std::span<const UpscaleDirtyRect> rects,
                                       int w, int h,
                                       std::vector<UpscaleDirtyRect>& out) {
  struct Box {
    int x0, y0, x1, y1;
  };
  struct Span {
    int x0, x1;
  };
  struct Scratch {
    std::vector<Box> boxes;
    std::vector<int> ys;
    std::vector<Box> active;
    std::vector<Span> spans;
    std::vector<std::size_t> open;
    std::vector<std::size_t> next_open;
  };
  thread_local Scratch scratch;
  auto& boxes = scratch.boxes;
  auto& ys = scratch.ys;
  auto& active = scratch.active;
  auto& spans = scratch.spans;
  auto& open = scratch.open;
  auto& next_open = scratch.next_open;
  boxes.clear();
  ys.clear();
  active.clear();
  open.clear();
  out.clear();

  for (const UpscaleDirtyRect& r : rects) {
    if (!r.has_changes) {
      continue;
    }
    const int x0 = std::clamp(r.x, 0, std::max(w, 0));
    const int y0 = std::clamp(r.y, 0, std::max(h, 0));
    const int x1 = static_cast<int>(std::clamp<std::int64_t>(
        static_cast<std::int64_t>(r.x) + r.w, 0, std::max(w, 0)));
    const int y1 = static_cast<int>(std::clamp<std::int64_t>(
        static_cast<std::int64_t>(r.y) + r.h, 0, std::max(h, 0)));
    if (x0 >= x1 || y0 >= y1) {
      continue;
    }
    boxes.push_back(Box{x0, y0, x1, y1});
    ys.push_back(y0);
    ys.push_back(y1);
  }
  if (boxes.empty()) {
    return UpscaleDirtyRect{};
  }
  std::sort(boxes.begin(), boxes.end(),
            [](const Box& a, const Box& b) { return a.y0 < b.y0; });
  std::sort(ys.begin(), ys.end());
  ys.erase(std::unique(ys.begin(), ys.end()), ys.end());

  std::size_t next_box = 0;
  for (std::size_t yi = 0; yi + 1u < ys.size(); ++yi) {
    const int ya = ys[yi];
    const int yb = ys[yi + 1u];
    std::erase_if(active, [ya](const Box& b) { return b.y1 <= ya; });
    while (next_box < boxes.size() && boxes[next_box].y0 <= ya) {
      active.push_back(boxes[next_box++]);
    }
    spans.clear();
    for (const Box& b : active) {
      spans.push_back(Span{b.x0, b.x1});
    }
    std::sort(spans.begin(), spans.end(),
              [](const Span& a, const Span& b) { return a.x0 < b.x0; });
    next_open.clear();
    std::size_t si = 0;
    while (si < spans.size()) {
      Span m = spans[si++];
      while (si < spans.size() && spans[si].x0 <= m.x1) {
        m.x1 = std::max(m.x1, spans[si++].x1);
      }
      bool extended = false;
      for (std::size_t oi : open) {
        UpscaleDirtyRect& o = out[oi];
        if (o.x == m.x0 && o.x + o.w == m.x1 && o.y + o.h == ya) {
          o.h += yb - ya;
          next_open.push_back(oi);
          extended = true;
          break;
        }
      }
      if (!extended) {
        next_open.push_back(out.size());
        out.push_back(UpscaleDirtyRect{.has_changes = true,
                                       .x = m.x0,
                                       .y = ya,
                                       .w = m.x1 - m.x0,
                                       .h = yb - ya});
      }
    }
    open.swap(next_open);
  }

  UpscaleDirtyRect u = out.front();
  int ux1 = u.x + u.w;
  int uy1 = u.y + u.h;
  for (const UpscaleDirtyRect& r : out) {
    u.x = std::min(u.x, r.x);
    u.y = std::min(u.y, r.y);
    ux1 = std::max(ux1, r.x + r.w);
    uy1 = std::max(uy1, r.y + r.h);
  }
  u.w = ux1 - u.x;
  u.h = uy1 - u.y;
  return u;
}

PixelUpscaler::PixelUpscaler(int num_threads)
    : num_threads_(std::clamp(num_threads, 1, 16)) {
  canvas_.assign(
      static_cast<std::size_t>(out_w_) * static_cast<std::size_t>(out_h_),
      0xFF000000u);
}

PixelUpscaler::~PixelUpscaler() = default;

void PixelUpscaler::set_thread_pool(ThreadPool* pool) {
  pool_ = pool;
  if (pool_ != nullptr) {
    owned_pool_.reset();
  }
}

int PixelUpscaler::scale_factor_for(UpscaleMode mode) noexcept {
  switch (mode) {
    case UpscaleMode::Nearest:
      return 1;
    case UpscaleMode::Sharp2x:
    case UpscaleMode::Scale2x:
    case UpscaleMode::Xbr2x:
      return 2;
    case UpscaleMode::Sharp4x:
    case UpscaleMode::Xbr4x:
      return 4;
  }
  return 4;
}

const char* PixelUpscaler::mode_name(UpscaleMode mode) noexcept {
  switch (mode) {
    case UpscaleMode::Nearest:
      return "nearest";
    case UpscaleMode::Sharp2x:
      return "sharp2x";
    case UpscaleMode::Sharp4x:
      return "sharp4x";
    case UpscaleMode::Scale2x:
      return "scale2x";
    case UpscaleMode::Xbr2x:
      return "xbr2x";
    case UpscaleMode::Xbr4x:
      return "xbr4x";
  }
  return "sharp4x";
}

bool PixelUpscaler::parse_mode(std::string_view text, UpscaleMode& out_mode) {
  const std::string lower = util::ascii_lower(text);
  if (lower == "nearest" || lower == "1x") {
    out_mode = UpscaleMode::Nearest;
    return true;
  }
  if (lower == "sharp2x" || lower == "sharp" || lower == "sharp-bilinear") {
    out_mode = UpscaleMode::Sharp2x;
    return true;
  }
  if (lower == "sharp4x" || lower == "sharp-4x") {
    out_mode = UpscaleMode::Sharp4x;
    return true;
  }
  if (lower == "scale2x" || lower == "epx") {
    out_mode = UpscaleMode::Scale2x;
    return true;
  }
  if (lower == "xbr2x") {
    out_mode = UpscaleMode::Xbr2x;
    return true;
  }
  if (lower == "xbr4x" || lower == "xbr") {
    out_mode = UpscaleMode::Xbr4x;
    return true;
  }
  return false;
}

void PixelUpscaler::set_canvas_enabled(bool enabled) {
  if (canvas_enabled_ == enabled) {
    return;
  }
  canvas_enabled_ = enabled;
  if (!canvas_enabled_) {
    canvas_.clear();
    canvas_.shrink_to_fit();
    dist_lut_.clear();
    dist_lut_.shrink_to_fit();
    dist_lut_valid_ = false;
  } else {
    canvas_.assign(
        static_cast<std::size_t>(out_w_) * static_cast<std::size_t>(out_h_),
        0xFF000000u);
    mode_dirty_ = true;
  }
}

void PixelUpscaler::set_mode(UpscaleMode mode) {
  if (mode_ == mode && !mode_dirty_) {
    return;
  }
  mode_ = mode;
  const int s = scale_factor_for(mode_);
  out_w_ = src_w_ * s;
  out_h_ = src_h_ * s;
  if (canvas_enabled_) {
    canvas_.assign(
        static_cast<std::size_t>(out_w_) * static_cast<std::size_t>(out_h_),
        0xFF000000u);
  }
  mode_dirty_ = true;
}

UpscaleMode PixelUpscaler::cycle_mode() {
  const int next = (static_cast<int>(mode_) + 1) % 6;
  set_mode(static_cast<UpscaleMode>(next));
  return mode_;
}

void PixelUpscaler::ensure_dist_lut(const std::array<std::uint32_t, 256>& pal) {
  if (mode_ != UpscaleMode::Xbr2x && mode_ != UpscaleMode::Xbr4x) {
    return;
  }
  if (dist_lut_valid_ && dist_lut_.size() == 256u * 256u &&
      std::memcmp(dist_lut_pal_.data(), pal.data(), sizeof(pal)) == 0) {
    return;
  }
  dist_lut_.resize(256u * 256u);
  int pr[256];
  int pg[256];
  int pb[256];
  for (int i = 0; i < 256; ++i) {
    const std::uint32_t c = pal[static_cast<std::size_t>(i)];
    pr[i] = static_cast<int>((c >> 16) & 0xFFu);
    pg[i] = static_cast<int>((c >> 8) & 0xFFu);
    pb[i] = static_cast<int>(c & 0xFFu);
  }
  for (int p = 0; p < 256; ++p) {
    int* const row_p = dist_lut_.data() + static_cast<std::size_t>(p) * 256u;
    row_p[p] = 0;
    const int rp = pr[p];
    const int gp = pg[p];
    const int bp = pb[p];
    for (int q = p + 1; q < 256; ++q) {
      const int dr = rp - pr[q];
      const int dg = gp - pg[q];
      const int db = bp - pb[q];
      const int dist = 3 * dr * dr + 4 * dg * dg + 2 * db * db;
      row_p[q] = dist;
      dist_lut_[static_cast<std::size_t>(q) * 256u +
                static_cast<std::size_t>(p)] = dist;
    }
  }
  dist_lut_pal_ = pal;
  dist_lut_valid_ = true;
}

void PixelUpscaler::dispatch_rows(int sy0, int sy1, int est_src_px,
                                  bool has_text,
                                  FunctionRef<void(int, int)> row_fn) {
  if (sy0 >= sy1) {
    return;
  }
  const int rows = sy1 - sy0;
  int min_rows = 32;
  int min_px = 4096;
  if (mode_ == UpscaleMode::Nearest) {
    if (!has_text) {
      row_fn(sy0, sy1);
      return;
    }
    min_rows = 64;
    min_px = 16384;
  } else if (mode_ == UpscaleMode::Sharp2x || mode_ == UpscaleMode::Sharp4x ||
             mode_ == UpscaleMode::Scale2x) {
    min_rows = 32;
    min_px = 16384;
  } else {
    min_rows = 16;
    min_px = 4096;
  }
  if (rows < min_rows || est_src_px < min_px) {
    row_fn(sy0, sy1);
    return;
  }

  ThreadPool* active_pool = pool_;
  if (active_pool == nullptr) {
    if (num_threads_ <= 1) {
      row_fn(sy0, sy1);
      return;
    }
    if (!owned_pool_) {
      owned_pool_ =
          std::make_unique<ThreadPool>(static_cast<unsigned>(num_threads_));
    }
    active_pool = owned_pool_.get();
  }
  if (active_pool->size() <= 1u) {
    row_fn(sy0, sy1);
    return;
  }

  const int lanes = std::max(1, static_cast<int>(active_pool->size()) * 2);
  const int grain = std::max(kMinPoolRowGrain, (rows + lanes - 1) / lanes);
  active_pool->parallel_for(sy0, sy1, grain, row_fn);
}

void PixelUpscaler::set_single_dirty_rect(const UpscaleDirtyRect& rect) {
  dirty_rects_[0] = rect;
  dirty_rects_[0].resized = false;
  dirty_rect_count_ = 1;
}

void PixelUpscaler::composite_text_band(int sy0, int sy1, int sx0, int sx1,
                                        const TextCompositeCtx& text_ctx) {
  if (text_ctx.text_4x_argb == nullptr || sy0 >= sy1 || sx0 >= sx1) {
    return;
  }
  const int s = scale_factor_for(mode_);
  const int ds = 4 / s;

  auto blend_sub = [&](int row0, int row1, int col0, int col1) {
    const int n = col1 - col0;
    if (n <= 0 || row0 >= row1) {
      return;
    }
    for (int oy = row0; oy < row1; ++oy) {
      std::uint32_t* const dst =
          canvas_.data() + static_cast<std::size_t>(oy) * out_w_ + col0;
      if (ds == 1) {
        const std::uint32_t* const src =
            text_ctx.text_4x_argb +
            static_cast<std::size_t>(oy) * GlyphLayer4x::kWidth + col0;
        simd::blend_row_4x(text_ctx.simd_level, dst, src, n, nullptr);
      } else {
        const std::uint32_t* const src_row0 =
            text_ctx.text_4x_argb +
            static_cast<std::size_t>(oy * ds) * GlyphLayer4x::kWidth +
            static_cast<std::size_t>(col0 * ds);
        simd::blend_row_box(text_ctx.simd_level, dst, src_row0,
                            GlyphLayer4x::kWidth, ds, n, nullptr);
      }
    }
  };

  if (text_ctx.active_tiles == nullptr) {
    blend_sub(sy0 * s, sy1 * s, sx0 * s, sx1 * s);
    return;
  }

  constexpr int kTile = VgaMode13Video::kTileSize;
  const int ty_start = sy0 >> 4;
  const int ty_end = (sy1 - 1) >> 4;
  const int tx_start = sx0 >> 4;
  const int tx_end = (sx1 - 1) >> 4;
  for (int ty = ty_start; ty <= ty_end; ++ty) {
    const std::uint8_t* const arow =
        text_ctx.active_tiles + ty * VgaMode13Video::kTilesX;
    const int ry0 = std::max(sy0, ty * kTile) * s;
    const int ry1 = std::min(sy1, (ty + 1) * kTile) * s;
    int tx = tx_start;
    while (tx <= tx_end) {
      if (arow[tx] == 0u) {
        ++tx;
        continue;
      }
      const int tx0 = tx;
      while (tx <= tx_end && arow[tx] != 0u) {
        ++tx;
      }
      const int cx0 = std::max(sx0, tx0 * kTile) * s;
      const int cx1 = std::min(sx1, tx * kTile) * s;
      blend_sub(ry0, ry1, cx0, cx1);
    }
  }
}

UpscaleDirtyRect PixelUpscaler::upscale_from_video(
    VgaMode13Video& video, const GlyphLayer4x* glyph_layer, bool force_full) {
  UpscaleDirtyRect rect{};
  dirty_rect_count_ = 0;
  last_dirty_tile_count_ = 0;
  std::array<std::uint8_t, VgaMode13Video::kTileCount> dirty{};
  bool palette_changed = false;
  const bool any_dirty = video.consume_dirty_tiles(dirty, palette_changed);

  const bool need_full = force_full || mode_dirty_ || palette_changed;
  if (!any_dirty && !need_full) {
    return rect;
  }
  const std::size_t needed_px =
      static_cast<std::size_t>(out_w_) * static_cast<std::size_t>(out_h_);
  if (canvas_.size() != needed_px) {
    canvas_.assign(needed_px, 0xFF000000u);
  }

  const auto& pal = video.latched_palette_argb();
  ensure_dist_lut(pal);
  rect.resized = mode_dirty_;
  mode_dirty_ = false;

  constexpr int kTile = VgaMode13Video::kTileSize;
  constexpr int tiles_x = VgaMode13Video::kTilesX;
  constexpr int tiles_y = VgaMode13Video::kTilesY;
  int sx0 = 0;
  int sy0 = 0;
  int sx1 = src_w_;
  int sy1 = src_h_;
  bool render_spans = false;
  int est_src_px = src_w_ * src_h_;

  if (need_full) {
    last_dirty_tile_count_ = tiles_x * tiles_y;
  } else {
    std::size_t n_spans = 0;
    int dirty_tiles = 0;
    for (int ty = 0; ty < tiles_y; ++ty) {
      span_row_begin_[static_cast<std::size_t>(ty)] = static_cast<int>(n_spans);
      const std::uint8_t* row = dirty.data() + ty * VgaMode13Video::kTilesX;
      int tx = 0;
      while (tx < tiles_x) {
        if (row[tx] == 0u) {
          ++tx;
          continue;
        }
        const int tx0 = tx;
        while (tx < tiles_x && row[tx] != 0u) {
          ++tx;
        }
        dirty_tiles += tx - tx0;
        src_spans_[n_spans++] = SrcSpan{
            .x0 = std::max(0, tx0 * kTile - kHaloPx),
            .x1 = std::min(src_w_, tx * kTile + kHaloPx),
            .y0 = std::max(0, ty * kTile - kHaloPx),
            .y1 = std::min(src_h_, (ty + 1) * kTile + kHaloPx),
        };
      }
    }
    span_row_begin_[static_cast<std::size_t>(tiles_y)] =
        static_cast<int>(n_spans);
    if (n_spans == 0u) {
      return rect;
    }
    last_dirty_tile_count_ = dirty_tiles;
    sx0 = src_w_;
    sy0 = src_h_;
    sx1 = 0;
    sy1 = 0;
    for (std::size_t i = 0; i < n_spans; ++i) {
      sx0 = std::min(sx0, src_spans_[i].x0);
      sy0 = std::min(sy0, src_spans_[i].y0);
      sx1 = std::max(sx1, src_spans_[i].x1);
      sy1 = std::max(sy1, src_spans_[i].y1);
    }
    render_spans = (dirty_policy_ == UpscaleDirtyPolicy::TileRowSpans);
    est_src_px = render_spans ? (dirty_tiles * kTile * kTile)
                              : ((sx1 - sx0) * (sy1 - sy0));
  }

  TextCompositeCtx text_ctx{};
  text_ctx.simd_level = simd::active_level();
  if (glyph_layer != nullptr && glyph_layer->has_hd_overlay()) {
    text_ctx.text_4x_argb = glyph_layer->latched_argb().data();
    text_ctx.active_tiles = glyph_layer->latched_active_tiles().data();
  }

  const std::uint8_t* src = video.latched_vram().data();
  const GlyphMaskCtx glyph_ctx =
      (mode_ == UpscaleMode::Nearest || mode_ == UpscaleMode::Sharp2x ||
       mode_ == UpscaleMode::Sharp4x || !video.latched_has_glyph_mask())
          ? GlyphMaskCtx{}
          : prepare_glyph_mask(&video.latched_glyph_tiles(),
                               video.latched_glyph_mask().data());
  const int s = scale_factor_for(mode_);
  if (render_spans) {
    dispatch_rows(sy0, sy1, est_src_px, text_ctx.text_4x_argb != nullptr,
                  [&](int r0, int r1) {
                    render_span_rows(r0, r1, src, pal, glyph_ctx, text_ctx);
                  });
    const std::size_t n_spans = static_cast<std::size_t>(
        span_row_begin_[static_cast<std::size_t>(tiles_y)]);
    for (std::size_t i = 0; i < n_spans; ++i) {
      const SrcSpan& sp = src_spans_[i];
      dirty_rects_[i] = UpscaleDirtyRect{
          .has_changes = true,
          .resized = false,
          .x = sp.x0 * s,
          .y = sp.y0 * s,
          .w = (sp.x1 - sp.x0) * s,
          .h = (sp.y1 - sp.y0) * s,
      };
    }
    dirty_rect_count_ = n_spans;
  } else {
    dispatch_rows(sy0, sy1, est_src_px, text_ctx.text_4x_argb != nullptr,
                  [&](int r0, int r1) {
                    render_rows_and_composite(r0, r1, sx0, sx1, src, pal,
                                              glyph_ctx, text_ctx);
                  });
  }

  rect.has_changes = true;
  rect.x = sx0 * s;
  rect.y = sy0 * s;
  rect.w = (sx1 - sx0) * s;
  rect.h = (sy1 - sy0) * s;
  if (!render_spans) {
    set_single_dirty_rect(rect);
  }
  return rect;
}

PixelUpscaler::GlyphMaskCtx PixelUpscaler::prepare_glyph_mask(
    const std::array<std::uint8_t, VgaMode13Video::kTileCount>* glyph_tiles,
    const std::uint8_t* glyph_mask) {
  constexpr int kTilesX = VgaMode13Video::kTilesX;
  constexpr int kTilesY = VgaMode13Video::kTilesY;
  constexpr int kTile = VgaMode13Video::kTileSize;
  std::array<std::uint8_t, VgaMode13Video::kTileCount> active_tiles{};
  bool any = false;
  if (glyph_tiles != nullptr) {
    for (std::size_t i = 0; i < VgaMode13Video::kTileCount; ++i) {
      if ((*glyph_tiles)[i] != 0u) {
        active_tiles[i] = 1u;
        any = true;
      }
    }
  } else if (glyph_mask != nullptr) {
    for (int ty = 0; ty < kTilesY; ++ty) {
      const int y0 = ty * kTile;
      const int y1 = std::min(src_h_, y0 + kTile);
      for (int tx = 0; tx < kTilesX; ++tx) {
        const int x0 = tx * kTile;
        const int x1 = std::min(src_w_, x0 + kTile);
        bool tile_any = false;
        for (int y = y0; y < y1 && !tile_any; ++y) {
          const std::uint8_t* const row =
              glyph_mask + static_cast<std::size_t>(y) * VgaMode13Video::kWidth;
          for (int x = x0; x < x1; ++x) {
            if (row[x] != 0u) {
              tile_any = true;
              break;
            }
          }
        }
        if (tile_any) {
          active_tiles[static_cast<std::size_t>(ty * kTilesX + tx)] = 1u;
          any = true;
        }
      }
    }
  }
  if (!any) {
    return GlyphMaskCtx{};
  }

  const std::uint8_t* eff_mask = glyph_mask;
  if (eff_mask == nullptr) {
    if (expanded_glyph_mask_.size() != VgaMode13Video::kVisibleBytes) {
      expanded_glyph_mask_.assign(VgaMode13Video::kVisibleBytes, 0u);
    } else {
      std::memset(expanded_glyph_mask_.data(), 0,
                  VgaMode13Video::kVisibleBytes);
    }
    for (int ty = 0; ty < kTilesY; ++ty) {
      const int y0 = ty * kTile;
      const int y1 = std::min(VgaMode13Video::kHeight, y0 + kTile);
      for (int tx = 0; tx < kTilesX; ++tx) {
        if (active_tiles[static_cast<std::size_t>(ty * kTilesX + tx)] == 0u) {
          continue;
        }
        const int x0 = tx * kTile;
        const std::size_t span = static_cast<std::size_t>(
            std::min(VgaMode13Video::kWidth, x0 + kTile) - x0);
        for (int y = y0; y < y1; ++y) {
          std::memset(expanded_glyph_mask_.data() +
                          static_cast<std::size_t>(y * VgaMode13Video::kWidth +
                                                   x0),
                      1, span);
        }
      }
    }
    eff_mask = expanded_glyph_mask_.data();
  }

  glyph_halo_tiles_.fill(0u);
  for (int ty = 0; ty < kTilesY; ++ty) {
    for (int tx = 0; tx < kTilesX; ++tx) {
      if (active_tiles[static_cast<std::size_t>(ty * kTilesX + tx)] == 0u) {
        continue;
      }
      const int ny0 = std::max(0, ty - 1);
      const int ny1 = std::min(kTilesY - 1, ty + 1);
      const int nx0 = std::max(0, tx - 1);
      const int nx1 = std::min(kTilesX - 1, tx + 1);
      for (int ny = ny0; ny <= ny1; ++ny) {
        for (int nx = nx0; nx <= nx1; ++nx) {
          glyph_halo_tiles_[static_cast<std::size_t>(ny * kTilesX + nx)] = 1u;
        }
      }
    }
  }
  return GlyphMaskCtx{
      .mask = eff_mask,
      .halo_tiles = glyph_halo_tiles_.data(),
  };
}

void PixelUpscaler::render_span_rows(
    int sy0, int sy1, const std::uint8_t* src,
    const std::array<std::uint32_t, 256>& pal,
    const GlyphMaskCtx& glyph_ctx,
    const TextCompositeCtx& text_ctx) {
  constexpr int kTile = VgaMode13Video::kTileSize;
  constexpr std::size_t kMaxRowIntervals =
      2u * ((VgaMode13Video::kTilesX + 1) / 2);
  constexpr int kLastTileRow = VgaMode13Video::kTilesY - 1;
  std::array<std::pair<int, int>, kMaxRowIntervals> iv{};

  int y = sy0;
  while (y < sy1) {
    const int ty0 = std::max(0, (y - kHaloPx) / kTile);
    const int ty1 = std::min(kLastTileRow, (y + kHaloPx) / kTile);
    int band_end = y + 1;
    while (band_end < sy1 &&
           std::max(0, (band_end - kHaloPx) / kTile) == ty0 &&
           std::min(kLastTileRow, (band_end + kHaloPx) / kTile) == ty1) {
      ++band_end;
    }

    std::size_t n = 0;
    for (int ty = ty0; ty <= ty1; ++ty) {
      const int b = span_row_begin_[static_cast<std::size_t>(ty)];
      const int e = span_row_begin_[static_cast<std::size_t>(ty) + 1u];
      for (int i = b; i < e; ++i) {
        const SrcSpan& sp = src_spans_[static_cast<std::size_t>(i)];
        iv[n++] = {sp.x0, sp.x1};
      }
    }
    if (n > 0u) {
      if (n > 1u) {
        std::sort(iv.begin(), iv.begin() + static_cast<std::ptrdiff_t>(n));
      }
      int cur0 = iv[0].first;
      int cur1 = iv[0].second;
      for (std::size_t i = 1; i < n; ++i) {
        if (iv[i].first <= cur1) {
          cur1 = std::max(cur1, iv[i].second);
        } else {
          render_rows_and_composite(y, band_end, cur0, cur1, src, pal,
                                    glyph_ctx, text_ctx);
          cur0 = iv[i].first;
          cur1 = iv[i].second;
        }
      }
      render_rows_and_composite(y, band_end, cur0, cur1, src, pal, glyph_ctx,
                                text_ctx);
    }
    y = band_end;
  }
}

void PixelUpscaler::upscale_full_buffer(
    const std::uint8_t* src_indices,
    const std::array<std::uint32_t, 256>& palette_argb,
    const std::array<std::uint8_t, VgaMode13Video::kTileCount>* glyph_tiles,
    const std::uint32_t* text_4x_argb, const std::uint8_t* glyph_mask) {
  const std::size_t needed_px =
      static_cast<std::size_t>(out_w_) * static_cast<std::size_t>(out_h_);
  if (canvas_.size() != needed_px) {
    canvas_.assign(needed_px, 0xFF000000u);
  }
  ensure_dist_lut(palette_argb);
  mode_dirty_ = false;
  TextCompositeCtx text_ctx{
      .text_4x_argb = text_4x_argb,
      .active_tiles = nullptr,
      .simd_level = simd::active_level(),
  };
  const GlyphMaskCtx glyph_ctx =
      (mode_ == UpscaleMode::Nearest || mode_ == UpscaleMode::Sharp2x ||
       mode_ == UpscaleMode::Sharp4x)
          ? GlyphMaskCtx{}
          : prepare_glyph_mask(glyph_tiles, glyph_mask);
  dispatch_rows(0, src_h_, src_w_ * src_h_, text_4x_argb != nullptr,
                [&](int r0, int r1) {
                  render_rows_and_composite(r0, r1, 0, src_w_, src_indices,
                                            palette_argb, glyph_ctx,
                                            text_ctx);
                });
  const UpscaleDirtyRect full{.has_changes = true,
                              .resized = false,
                              .x = 0,
                              .y = 0,
                              .w = out_w_,
                              .h = out_h_};
  last_dirty_tile_count_ = VgaMode13Video::kTileCount;
  set_single_dirty_rect(full);
}

void PixelUpscaler::render_rows_and_composite(
    int sy0, int sy1, int sx0, int sx1, const std::uint8_t* src,
    const std::array<std::uint32_t, 256>& pal,
    const GlyphMaskCtx& glyph_ctx,
    const TextCompositeCtx& text_ctx) {
  switch (mode_) {
    case UpscaleMode::Nearest:
      render_rows_nearest(sy0, sy1, sx0, sx1, src, pal);
      break;
    case UpscaleMode::Sharp2x:
      render_rows_sharp2x(sy0, sy1, sx0, sx1, src, pal);
      break;
    case UpscaleMode::Sharp4x:
      render_rows_sharp4x(sy0, sy1, sx0, sx1, src, pal);
      break;
    case UpscaleMode::Scale2x:
      render_rows_scale2x(sy0, sy1, sx0, sx1, src, pal, glyph_ctx);
      break;
    case UpscaleMode::Xbr2x:
      render_rows_xbr<false>(sy0, sy1, sx0, sx1, src, pal, glyph_ctx,
                             text_ctx.simd_level);
      break;
    case UpscaleMode::Xbr4x:
      render_rows_xbr<true>(sy0, sy1, sx0, sx1, src, pal, glyph_ctx,
                            text_ctx.simd_level);
      break;
  }
  if (text_ctx.text_4x_argb != nullptr) {
    composite_text_band(sy0, sy1, sx0, sx1, text_ctx);
  }
}

void PixelUpscaler::render_rows_nearest(
    int sy0, int sy1, int sx0, int sx1, const std::uint8_t* src,
    const std::array<std::uint32_t, 256>& pal) {
  constexpr int kStride = VgaMode13Video::kWidth;
  for (int y = sy0; y < sy1; ++y) {
    const std::uint8_t* srow = src + y * kStride;
    std::uint32_t* drow = canvas_.data() + y * out_w_;
    for (int x = sx0; x < sx1; ++x) {
      drow[x] = pal[srow[x]];
    }
  }
}

void PixelUpscaler::render_rows_sharp2x(
    int sy0, int sy1, int sx0, int sx1, const std::uint8_t* src,
    const std::array<std::uint32_t, 256>& pal) {
  constexpr int kStride = VgaMode13Video::kWidth;
  const std::size_t row_bytes =
      static_cast<std::size_t>(sx1 - sx0) * 2u * sizeof(std::uint32_t);
  for (int y = sy0; y < sy1; ++y) {
    const std::uint8_t* srow = src + y * kStride;
    std::uint32_t* drow0 = canvas_.data() + (y * 2) * out_w_;
    std::uint32_t* drow1 = drow0 + out_w_;
    for (int x = sx0; x < sx1; ++x) {
      const std::uint32_t c = pal[srow[x]];
      drow0[x * 2 + 0] = c;
      drow0[x * 2 + 1] = c;
    }
    std::memcpy(drow1 + sx0 * 2, drow0 + sx0 * 2, row_bytes);
  }
}

void PixelUpscaler::render_rows_sharp4x(
    int sy0, int sy1, int sx0, int sx1, const std::uint8_t* src,
    const std::array<std::uint32_t, 256>& pal) {
  constexpr int kStride = VgaMode13Video::kWidth;
  const std::size_t row_bytes =
      static_cast<std::size_t>(sx1 - sx0) * 4u * sizeof(std::uint32_t);
  const int dx0 = sx0 * 4;
  for (int y = sy0; y < sy1; ++y) {
    const std::uint8_t* srow = src + y * kStride;
    std::uint32_t* drow0 = canvas_.data() + (y * 4) * out_w_;
    for (int x = sx0; x < sx1; ++x) {
      const std::uint32_t c = pal[srow[x]];
#if defined(__SSE2__)
      _mm_storeu_si128(reinterpret_cast<__m128i*>(drow0 + x * 4),
                       _mm_set1_epi32(static_cast<int>(c)));
#else
      drow0[x * 4 + 0] = c;
      drow0[x * 4 + 1] = c;
      drow0[x * 4 + 2] = c;
      drow0[x * 4 + 3] = c;
#endif
    }
    std::memcpy(drow0 + out_w_ + dx0, drow0 + dx0, row_bytes);
    std::memcpy(drow0 + out_w_ * 2 + dx0, drow0 + dx0, row_bytes);
    std::memcpy(drow0 + out_w_ * 3 + dx0, drow0 + dx0, row_bytes);
  }
}

void PixelUpscaler::render_rows_scale2x(
    int sy0, int sy1, int sx0, int sx1, const std::uint8_t* src,
    const std::array<std::uint32_t, 256>& pal,
    const GlyphMaskCtx& glyph_ctx) {
  constexpr int kStride = VgaMode13Video::kWidth;
  const int W = src_w_;
  const int H = src_h_;

  for (int y = sy0; y < sy1; ++y) {
    const std::uint8_t* row_m = src + std::max(0, y - 1) * kStride;
    const std::uint8_t* row_0 = src + y * kStride;
    const std::uint8_t* row_p = src + std::min(H - 1, y + 1) * kStride;
    std::uint32_t* drow0 = canvas_.data() + (y * 2) * out_w_;
    std::uint32_t* drow1 = drow0 + out_w_;
    const std::uint8_t* const halo_row =
        glyph_ctx.halo_tiles
            ? (glyph_ctx.halo_tiles + (y >> 4) * VgaMode13Video::kTilesX)
            : nullptr;

    int x = sx0;
    while (x < sx1) {
      if (halo_row != nullptr && halo_row[x >> 4] != 0u) {
        const int run_end = std::min(sx1, ((x >> 4) + 1) << 4);
        const std::uint8_t* const gmask = glyph_ctx.mask;
        for (; x < run_end; ++x) {
          const std::size_t center =
              static_cast<std::size_t>(y) * kStride + static_cast<std::size_t>(x);
          const std::uint8_t E = row_0[x];
          if (gmask[center] != 0u) {
            const std::uint32_t pe = pal[E];
            drow0[x * 2 + 0] = pe;
            drow0[x * 2 + 1] = pe;
            drow1[x * 2 + 0] = pe;
            drow1[x * 2 + 1] = pe;
            continue;
          }
          auto sample_bg = [&](int nx, int ny) noexcept -> std::uint8_t {
            const int cx = std::clamp(nx, 0, W - 1);
            const int cy = std::clamp(ny, 0, H - 1);
            const std::size_t off = static_cast<std::size_t>(cy) * kStride +
                                    static_cast<std::size_t>(cx);
            return (gmask[off] != 0u) ? E : src[off];
          };
          const std::uint8_t B = sample_bg(x, y - 1);
          const std::uint8_t D = sample_bg(x - 1, y);
          const std::uint8_t F = sample_bg(x + 1, y);
          const std::uint8_t Hh = sample_bg(x, y + 1);
          std::uint8_t e0 = E, e1 = E, e2 = E, e3 = E;
          if (B != Hh && D != F) {
            if (D == B) e0 = D;
            if (B == F) e1 = F;
            if (D == Hh) e2 = D;
            if (Hh == F) e3 = F;
          }
          drow0[x * 2 + 0] = pal[e0];
          drow0[x * 2 + 1] = pal[e1];
          drow1[x * 2 + 0] = pal[e2];
          drow1[x * 2 + 1] = pal[e3];
        }
        continue;
      }

      int run_end = sx1;
      if (halo_row != nullptr) {
        int tx = x >> 4;
        while ((tx << 4) < sx1 && halo_row[tx] == 0u) {
          ++tx;
        }
        run_end = std::min(sx1, tx << 4);
      }

      auto emit_epx = [&](int px, std::uint8_t D, std::uint8_t F) noexcept {
        const std::uint8_t B = row_m[px];
        const std::uint8_t E = row_0[px];
        const std::uint8_t Hh = row_p[px];
        std::uint8_t e0 = E, e1 = E, e2 = E, e3 = E;
        if (B != Hh && D != F) {
          if (D == B) e0 = D;
          if (B == F) e1 = F;
          if (D == Hh) e2 = D;
          if (Hh == F) e3 = F;
        }
        drow0[px * 2 + 0] = pal[e0];
        drow0[px * 2 + 1] = pal[e1];
        drow1[px * 2 + 0] = pal[e2];
        drow1[px * 2 + 1] = pal[e3];
      };

      if (x == 0 && x < run_end) {
        emit_epx(0, row_0[0], (W > 1) ? row_0[1] : row_0[0]);
        ++x;
      }
      const int int_end = std::min(run_end, W - 1);
      for (; x < int_end; ++x) {
        emit_epx(x, row_0[x - 1], row_0[x + 1]);
      }
      if (x < run_end) {
        emit_epx(x, (x > 0) ? row_0[x - 1] : row_0[x], row_0[x]);
        ++x;
      }
    }
  }
}

template <bool kIs4x>
void PixelUpscaler::render_rows_xbr(
    int sy0, int sy1, int sx0, int sx1, const std::uint8_t* src,
    const std::array<std::uint32_t, 256>& pal,
    const GlyphMaskCtx& glyph_ctx,
    simd::SimdLevel simd_level) {
  constexpr int kStride = VgaMode13Video::kWidth;
  const int W = src_w_;
  const int H = src_h_;
  const int* const dist = dist_lut_.data();
  std::uint32_t* const canvas = canvas_.data();
  const int out_w = out_w_;

  for (int y = sy0; y < sy1; ++y) {
    const bool interior_y = (y >= 2 && y < H - 2);
    const std::uint8_t* const rm2 =
        interior_y ? (src + (y - 2) * kStride) : nullptr;
    const std::uint8_t* const rm1 =
        interior_y ? (src + (y - 1) * kStride) : nullptr;
    const std::uint8_t* const r0 = src + y * kStride;
    const std::uint8_t* const rp1 =
        interior_y ? (src + (y + 1) * kStride) : nullptr;
    const std::uint8_t* const rp2 =
        interior_y ? (src + (y + 2) * kStride) : nullptr;
    const std::uint8_t* const halo_row =
        glyph_ctx.halo_tiles
            ? (glyph_ctx.halo_tiles + (y >> 4) * VgaMode13Video::kTilesX)
            : nullptr;

    int x = sx0;
    while (x < sx1) {
      if (halo_row != nullptr && halo_row[x >> 4] != 0u) {
        const int run_end = std::min(sx1, ((x >> 4) + 1) << 4);
        for (; x < run_end; ++x) {
          solve_masked_px<kIs4x>(x, y, W, H, src, glyph_ctx.mask, pal, dist,
                                 canvas, out_w);
        }
        continue;
      }

      int run_end = sx1;
      if (halo_row != nullptr) {
        int tx = x >> 4;
        while ((tx << 4) < sx1 && halo_row[tx] == 0u) {
          ++tx;
        }
        run_end = std::min(sx1, tx << 4);
      }

      if (!interior_y) {
        for (; x < run_end; ++x) {
          solve_border_px<kIs4x>(x, y, W, H, src, pal, dist, canvas, out_w);
        }
        continue;
      }

      const int left_end = std::min(run_end, 2);
      for (; x < left_end; ++x) {
        solve_border_px<kIs4x>(x, y, W, H, src, pal, dist, canvas, out_w);
      }

      const int int_end = std::min(run_end, W - 2);
      for (; x + 32 <= int_end; x += 32) {
        const std::uint32_t bypass =
            simd::classify_xbr_bypass_32(simd_level, rm1 + x, r0 + x, rp1 + x);
        if (bypass == 0xFFFFFFFFu) {
          for (int k = 0; k < 32; ++k) {
            emit_solid_px<kIs4x>(canvas, out_w, x + k, y, pal[r0[x + k]]);
          }
        } else {
          for (int k = 0; k < 32; ++k) {
            if ((bypass >> k) & 1u) {
              emit_solid_px<kIs4x>(canvas, out_w, x + k, y, pal[r0[x + k]]);
            } else {
              solve_interior_px<kIs4x>(x + k, y, rm2, rm1, r0, rp1, rp2, pal,
                                       dist, canvas, out_w);
            }
          }
        }
      }
      for (; x < int_end; ++x) {
        const std::uint8_t e = r0[x];
        const std::uint8_t a = rm1[x - 1], b = rm1[x], c = rm1[x + 1];
        const std::uint8_t d_px = r0[x - 1], f = r0[x + 1];
        const std::uint8_t g = rp1[x - 1], h = rp1[x], i = rp1[x + 1];
        if ((a == e && b == e && c == e && d_px == e && f == e && g == e &&
             h == e && i == e) ||
            is_checkerboard_dither(a, b, c, d_px, e, f, g, h, i)) {
          emit_solid_px<kIs4x>(canvas, out_w, x, y, pal[e]);
        } else {
          solve_xbr_pixel<kIs4x>(x, y, e, pal[e], rm2[x - 1], rm2[x],
                                 rm2[x + 1], rm1[x - 2], a, b, c, rm1[x + 2],
                                 r0[x - 2], d_px, f, r0[x + 2], rp1[x - 2], g,
                                 h, i, rp1[x + 2], rp2[x - 1], rp2[x],
                                 rp2[x + 1], pal, dist, canvas, out_w);
        }
      }

      for (; x < run_end; ++x) {
        solve_border_px<kIs4x>(x, y, W, H, src, pal, dist, canvas, out_w);
      }
    }
  }
}

}  // namespace pal
