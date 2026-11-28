#include "gpu/gl_shaders.h"

namespace pal::gpu {

const char* fullscreen_vertex_shader_src() noexcept {
  return R"GLSL(#version 330 core
uniform int u_flip_y;
out vec2 v_uv;

void main() {
  float x = float((gl_VertexID & 1) << 2) - 1.0;
  float y = float((gl_VertexID & 2) << 1) - 1.0;
  vec2 uv = vec2((x + 1.0) * 0.5, (y + 1.0) * 0.5);
  if (u_flip_y != 0) {
    uv.y = 1.0 - uv.y;
  }
  v_uv = uv;
  gl_Position = vec4(x, y, 0.0, 1.0);
}
)GLSL";
}

const char* upscale_composite_fragment_shader_src() noexcept {
  return R"GLSL(#version 330 core
uniform usampler2D u_vram;
uniform usampler2D u_palette_tex;
uniform usampler2D u_glyph;
uniform usampler2D u_text_4x;

uniform ivec2 u_src_size;
uniform int u_mode;
uniform int u_scale;
uniform int u_text_active;

in vec2 v_uv;
layout(location = 0) out vec4 frag_color;

uint sample_vram(int x, int y) {
  int cx = clamp(x, 0, u_src_size.x - 1);
  int cy = clamp(y, 0, u_src_size.y - 1);
  return texelFetch(u_vram, ivec2(cx, cy), 0).r;
}

// Host little-endian 0xFFRRGGBB uploaded as GL_RGBA_INTEGER + GL_UNSIGNED_BYTE
// lands in RGBA channels as (B, G, R, A); .bgr restores exact (R, G, B).
uvec3 fetch_palette(uint idx) {
  return texelFetch(u_palette_tex, ivec2(int(idx), 0), 0).bgr;
}

bool is_glyph_tile(int x, int y) {
  return texelFetch(u_glyph, ivec2(x >> 4, y >> 4), 0).r != 0u;
}

int color_dist(uint p, uint q) {
  if (p == q) {
    return 0;
  }
  ivec3 dp = ivec3(fetch_palette(p)) - ivec3(fetch_palette(q));
  return 3 * dp.r * dp.r + 4 * dp.g * dp.g + 2 * dp.b * dp.b;
}

uvec3 blend50(uvec3 a, uvec3 b) {
  return (((a ^ b) & uvec3(254u)) >> 1u) + (a & b);
}

uvec3 blend75(uvec3 primary, uvec3 secondary) {
  return blend50(primary, blend50(primary, secondary));
}

bool is_checkerboard_dither(uint a, uint b, uint c, uint d, uint e,
                            uint f, uint g, uint h, uint i) {
  return (e == a && b == d && e != b) ||
         (e == c && b == f && e != b) ||
         (e == g && d == h && e != d) ||
         (e == i && f == h && e != f);
}

bool xbr_corner(uint e, uint p_diag, uint p_h, uint p_v, uint p_opp_v,
                uint p_opp_h, uint p_far_h1, uint p_far_h2, uint p_far_v1,
                uint p_far_v2, out uvec3 out_color) {
  out_color = fetch_palette(e);
  if (e == p_h && e == p_v) {
    return false;
  }
  int wd1 = color_dist(e, p_diag) + color_dist(e, p_opp_v) +
            color_dist(e, p_opp_h) + color_dist(p_far_v2, p_h) +
            color_dist(p_far_h2, p_v) + 4 * color_dist(p_v, p_h);
  int wd2 = color_dist(p_v, p_far_v1) + color_dist(p_v, p_opp_h) +
            color_dist(p_h, p_far_h1) + color_dist(p_h, p_opp_v) +
            4 * color_dist(e, p_diag);
  if (wd1 < wd2) {
    uint cand = (color_dist(e, p_h) <= color_dist(e, p_v)) ? p_h : p_v;
    if (cand != e) {
      out_color = fetch_palette(cand);
      return true;
    }
  }
  return false;
}

void fill_4x_corner(inout uvec3 block[16], bool active, uvec3 pe, uvec3 cc,
                    uint e, uint d_px, uint f, uint p_h, uint p_v,
                    uint p_adj_h, uint p_adj_v, int r_outer, int c_outer,
                    int r_step, int c_step) {
  if (!active) {
    return;
  }
  int fg = color_dist(p_h, p_adj_v);
  int hc = color_dist(p_v, p_adj_h);
  bool steep_v = (2 * fg <= hc) && (e != p_adj_v) &&
                 (d_px != p_adj_v || f != p_adj_v);
  bool steep_h = (2 * hc <= fg) && (e != p_adj_h);

  block[r_outer * 4 + c_outer] = cc;
  if (steep_v && steep_h) {
    block[(r_outer + r_step) * 4 + c_outer] = blend75(cc, pe);
    block[r_outer * 4 + (c_outer + c_step)] = blend75(cc, pe);
    block[(r_outer + r_step) * 4 + (c_outer + c_step)] = blend50(cc, pe);
  } else if (steep_v) {
    block[(r_outer + r_step) * 4 + c_outer] = cc;
    block[r_outer * 4 + (c_outer + c_step)] = blend50(cc, pe);
    block[(r_outer + r_step * 2) * 4 + c_outer] = blend50(cc, pe);
  } else if (steep_h) {
    block[r_outer * 4 + (c_outer + c_step)] = cc;
    block[(r_outer + r_step) * 4 + c_outer] = blend50(cc, pe);
    block[r_outer * 4 + (c_outer + c_step * 2)] = blend50(cc, pe);
  } else {
    block[(r_outer + r_step) * 4 + c_outer] = blend50(cc, pe);
    block[r_outer * 4 + (c_outer + c_step)] = blend50(cc, pe);
  }
}

uvec3 upscale_base_pixel(int sx, int sy, int sub_x, int sub_y) {
  uint e = sample_vram(sx, sy);
  uvec3 pe = fetch_palette(e);

  if (u_mode == 0 || u_mode == 1) {
    return pe;
  }
  if (is_glyph_tile(sx, sy)) {
    return pe;
  }

  if (u_mode == 2) {
    uint B = sample_vram(sx, sy - 1);
    uint D = sample_vram(sx - 1, sy);
    uint F = sample_vram(sx + 1, sy);
    uint Hh = sample_vram(sx, sy + 1);
    uint sel = e;
    if (B != Hh && D != F) {
      if (sub_y == 0) {
        if (sub_x == 0) {
          if (D == B) sel = D;
        } else {
          if (B == F) sel = F;
        }
      } else {
        if (sub_x == 0) {
          if (D == Hh) sel = D;
        } else {
          if (Hh == F) sel = F;
        }
      }
    }
    return fetch_palette(sel);
  }

  uint a = sample_vram(sx - 1, sy - 1);
  uint b = sample_vram(sx, sy - 1);
  uint c = sample_vram(sx + 1, sy - 1);
  uint d_px = sample_vram(sx - 1, sy);
  uint f = sample_vram(sx + 1, sy);
  uint g = sample_vram(sx - 1, sy + 1);
  uint h = sample_vram(sx, sy + 1);
  uint i = sample_vram(sx + 1, sy + 1);

  if (a == e && b == e && c == e && d_px == e &&
      f == e && g == e && h == e && i == e) {
    return pe;
  }
  if (is_checkerboard_dither(a, b, c, d_px, e, f, g, h, i)) {
    return pe;
  }

  uint a1 = sample_vram(sx - 1, sy - 2);
  uint b1 = sample_vram(sx, sy - 2);
  uint c1 = sample_vram(sx + 1, sy - 2);
  uint a0 = sample_vram(sx - 2, sy - 1);
  uint c4 = sample_vram(sx + 2, sy - 1);
  uint d0 = sample_vram(sx - 2, sy);
  uint f4 = sample_vram(sx + 2, sy);
  uint g0 = sample_vram(sx - 2, sy + 1);
  uint i4 = sample_vram(sx + 2, sy + 1);
  uint g5 = sample_vram(sx - 1, sy + 2);
  uint h5 = sample_vram(sx, sy + 2);
  uint i5 = sample_vram(sx + 1, sy + 2);

  if (u_mode == 3) {
    uvec3 cc = pe;
    bool ed = false;
    if (sub_y == 0) {
      if (sub_x == 0) {
        ed = xbr_corner(e, a, d_px, b, g, c, a0, d0, a1, b1, cc);
      } else {
        ed = xbr_corner(e, c, f, b, i, a, c4, f4, c1, b1, cc);
      }
    } else {
      if (sub_x == 0) {
        ed = xbr_corner(e, g, d_px, h, a, i, g0, d0, g5, h5, cc);
      } else {
        ed = xbr_corner(e, i, f, h, c, g, i4, f4, i5, h5, cc);
      }
    }
    return ed ? blend50(pe, cc) : pe;
  }

  uvec3 col_br = pe;
  uvec3 col_bl = pe;
  uvec3 col_tr = pe;
  uvec3 col_tl = pe;
  bool ed_br = xbr_corner(e, i, f, h, c, g, i4, f4, i5, h5, col_br);
  bool ed_bl = xbr_corner(e, g, d_px, h, a, i, g0, d0, g5, h5, col_bl);
  bool ed_tr = xbr_corner(e, c, f, b, i, a, c4, f4, c1, b1, col_tr);
  bool ed_tl = xbr_corner(e, a, d_px, b, g, c, a0, d0, a1, b1, col_tl);

  uvec3 block[16];
  for (int k = 0; k < 16; ++k) {
    block[k] = pe;
  }
  fill_4x_corner(block, ed_tl, pe, col_tl, e, d_px, f, d_px, b, c, g, 0, 0, 1, 1);
  fill_4x_corner(block, ed_tr, pe, col_tr, e, d_px, f, f, b, a, i, 0, 3, 1, -1);
  fill_4x_corner(block, ed_bl, pe, col_bl, e, d_px, f, d_px, h, i, a, 3, 0, -1, 1);
  fill_4x_corner(block, ed_br, pe, col_br, e, d_px, f, f, h, c, g, 3, 3, -1, -1);
  return block[sub_y * 4 + sub_x];
}

uvec4 fetch_text_argb(int hx, int hy) {
  return texelFetch(u_text_4x, ivec2(hx, hy), 0).bgra;
}

uvec4 sample_text_for_output(int ox, int oy) {
  if (u_scale == 4) {
    return fetch_text_argb(ox, oy);
  }
  int ds = 4 / u_scale;
  int hx0 = ox * ds;
  int hy0 = oy * ds;
  uint sum_a = 0u;
  uvec3 sum_rgb = uvec3(0u);
  uint cnt_a = 0u;
  for (int by = 0; by < ds; ++by) {
    for (int bx = 0; bx < ds; ++bx) {
      uvec4 p = fetch_text_argb(hx0 + bx, hy0 + by);
      uint pa = p.a;
      sum_a += pa;
      if (pa > 0u) {
        sum_rgb += p.rgb * pa;
        cnt_a += pa;
      }
    }
  }
  uint nsub = uint(ds * ds);
  uint avg_a = (sum_a + (nsub >> 1u)) / nsub;
  if (avg_a == 0u || cnt_a == 0u) {
    return uvec4(0u);
  }
  uvec3 avg_rgb = (sum_rgb + uvec3(cnt_a >> 1u)) / cnt_a;
  return uvec4(avg_rgb, avg_a);
}

void main() {
  ivec2 out_xy = ivec2(gl_FragCoord.xy);
  int ox = out_xy.x;
  int oy = out_xy.y;
  int sx = ox / u_scale;
  int sy = oy / u_scale;
  int sub_x = ox - sx * u_scale;
  int sub_y = oy - sy * u_scale;

  uvec3 dst_rgb = upscale_base_pixel(sx, sy, sub_x, sub_y);

  if (u_text_active != 0 && sx < u_src_size.x && sy < u_src_size.y) {
    uvec4 txt = sample_text_for_output(ox, oy);
    if (txt.a == 255u) {
      dst_rgb = txt.rgb;
    } else if (txt.a > 0u) {
      uint inv_a = 255u - txt.a;
      dst_rgb = (txt.rgb * txt.a + dst_rgb * inv_a + uvec3(127u)) / 255u;
    }
  }

  frag_color = vec4(vec3(dst_rgb) * (1.0 / 255.0), 1.0);
}
)GLSL";
}

const char* present_fragment_shader_src() noexcept {
  return R"GLSL(#version 330 core
uniform sampler2D u_frame;
in vec2 v_uv;
layout(location = 0) out vec4 frag_color;

void main() {
  frag_color = vec4(texture(u_frame, v_uv).rgb, 1.0);
}
)GLSL";
}

}  // namespace pal::gpu
