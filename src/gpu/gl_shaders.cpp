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
uniform int u_glyph_active;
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

bool is_glyph_pixel(int x, int y) {
  if (u_glyph_active == 0) {
    return false;
  }
  int cx = clamp(x, 0, u_src_size.x - 1);
  int cy = clamp(y, 0, u_src_size.y - 1);
  return texelFetch(u_glyph, ivec2(cx, cy), 0).r != 0u;
}

uint sample_vram_bg(int x, int y, uint fallback_e) {
  int cx = clamp(x, 0, u_src_size.x - 1);
  int cy = clamp(y, 0, u_src_size.y - 1);
  if (u_glyph_active != 0 &&
      texelFetch(u_glyph, ivec2(cx, cy), 0).r != 0u) {
    return fallback_e;
  }
  return texelFetch(u_vram, ivec2(cx, cy), 0).r;
}

int color_dist_rgb(ivec3 cp, ivec3 cq) {
  ivec3 dp = cp - cq;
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

bool xbr_corner_eval(uint e, ivec3 ce, uint p_diag, uint p_h, uint p_v,
                     uint p_opp_v, uint p_opp_h, uint p_far_h1, uint p_far_h2,
                     uint p_far_v1, uint p_far_v2, out uvec3 out_color,
                     out int out_d_h_oppv, out int out_d_v_opph,
                     out ivec3 out_ch, out ivec3 out_cv,
                     out ivec3 out_copp_v, out ivec3 out_copp_h) {
  out_color = uvec3(ce);
  out_d_h_oppv = 0;
  out_d_v_opph = 0;
  out_ch = ivec3(0);
  out_cv = ivec3(0);
  out_copp_v = ivec3(0);
  out_copp_h = ivec3(0);
  if (e == p_h && e == p_v) {
    return false;
  }
  ivec3 c_diag = ivec3(fetch_palette(p_diag));
  ivec3 c_h = ivec3(fetch_palette(p_h));
  ivec3 c_v = ivec3(fetch_palette(p_v));
  ivec3 c_opp_v = ivec3(fetch_palette(p_opp_v));
  ivec3 c_opp_h = ivec3(fetch_palette(p_opp_h));
  ivec3 c_far_h1 = ivec3(fetch_palette(p_far_h1));
  ivec3 c_far_h2 = ivec3(fetch_palette(p_far_h2));
  ivec3 c_far_v1 = ivec3(fetch_palette(p_far_v1));
  ivec3 c_far_v2 = ivec3(fetch_palette(p_far_v2));

  int d_e_diag = color_dist_rgb(ce, c_diag);
  int d_h_oppv = color_dist_rgb(c_h, c_opp_v);
  int d_v_opph = color_dist_rgb(c_v, c_opp_h);
  int wd1 = d_e_diag + color_dist_rgb(ce, c_opp_v) +
            color_dist_rgb(ce, c_opp_h) + color_dist_rgb(c_far_v2, c_h) +
            color_dist_rgb(c_far_h2, c_v) + 4 * color_dist_rgb(c_v, c_h);
  int wd2 = color_dist_rgb(c_v, c_far_v1) + d_v_opph +
            color_dist_rgb(c_h, c_far_h1) + d_h_oppv + 4 * d_e_diag;
  if (wd1 < wd2) {
    int de_h = color_dist_rgb(ce, c_h);
    int de_v = color_dist_rgb(ce, c_v);
    uint cand = (de_h <= de_v) ? p_h : p_v;
    if (cand != e) {
      out_color = (de_h <= de_v) ? uvec3(c_h) : uvec3(c_v);
      out_d_h_oppv = d_h_oppv;
      out_d_v_opph = d_v_opph;
      out_ch = c_h;
      out_cv = c_v;
      out_copp_v = c_opp_v;
      out_copp_h = c_opp_h;
      return true;
    }
  }
  return false;
}

// Evaluates a single 4x corner (0=tl, 1=tr, 2=bl, 3=br) at its local subpixel
// coordinate (lr, lc). Returns true iff that corner writes (lr, lc), avoiding
// the 16-element local array and computing only the 1-2 relevant corners per
// fragment with exact tl -> tr -> bl -> br overwrite priority.
bool eval_4x_corner_at(int corner, int lr, int lc, int sx, int sy, uint e,
                       uvec3 pe, ivec3 ce, uint a, uint b, uint c, uint d_px,
                       uint f, uint g, uint h, uint i, out uvec3 out_col) {
  out_col = pe;
  uvec3 cc = pe;
  int d_h_oppv = 0;
  int d_v_opph = 0;
  ivec3 ch = ivec3(0);
  ivec3 cv = ivec3(0);
  ivec3 copp_v = ivec3(0);
  ivec3 copp_h = ivec3(0);
  bool ed = false;
  uint p_adj_h = 0u;
  uint p_adj_v = 0u;

  if (corner == 0) {
    uint a0 = sample_vram_bg(sx - 2, sy - 1, e);
    uint d0 = sample_vram_bg(sx - 2, sy, e);
    uint a1 = sample_vram_bg(sx - 1, sy - 2, e);
    uint b1 = sample_vram_bg(sx, sy - 2, e);
    ed = xbr_corner_eval(e, ce, a, d_px, b, g, c, a0, d0, a1, b1, cc,
                         d_h_oppv, d_v_opph, ch, cv, copp_v, copp_h);
    p_adj_h = c;
    p_adj_v = g;
  } else if (corner == 1) {
    uint c4 = sample_vram_bg(sx + 2, sy - 1, e);
    uint f4 = sample_vram_bg(sx + 2, sy, e);
    uint c1 = sample_vram_bg(sx + 1, sy - 2, e);
    uint b1 = sample_vram_bg(sx, sy - 2, e);
    ed = xbr_corner_eval(e, ce, c, f, b, i, a, c4, f4, c1, b1, cc,
                         d_h_oppv, d_v_opph, ch, cv, copp_v, copp_h);
    p_adj_h = a;
    p_adj_v = i;
  } else if (corner == 2) {
    uint g0 = sample_vram_bg(sx - 2, sy + 1, e);
    uint d0 = sample_vram_bg(sx - 2, sy, e);
    uint g5 = sample_vram_bg(sx - 1, sy + 2, e);
    uint h5 = sample_vram_bg(sx, sy + 2, e);
    ed = xbr_corner_eval(e, ce, g, d_px, h, a, i, g0, d0, g5, h5, cc,
                         d_h_oppv, d_v_opph, ch, cv, copp_v, copp_h);
    p_adj_h = i;
    p_adj_v = a;
  } else {
    uint i4 = sample_vram_bg(sx + 2, sy + 1, e);
    uint f4 = sample_vram_bg(sx + 2, sy, e);
    uint i5 = sample_vram_bg(sx + 1, sy + 2, e);
    uint h5 = sample_vram_bg(sx, sy + 2, e);
    ed = xbr_corner_eval(e, ce, i, f, h, c, g, i4, f4, i5, h5, cc,
                         d_h_oppv, d_v_opph, ch, cv, copp_v, copp_h);
    p_adj_h = c;
    p_adj_v = g;
  }

  if (!ed) {
    return false;
  }
  if (lr == 0 && lc == 0) {
    out_col = cc;
    return true;
  }

  int fg = (corner == 3) ? color_dist_rgb(ch, copp_h) : d_h_oppv;
  int hc = (corner == 3) ? color_dist_rgb(cv, copp_v) : d_v_opph;
  bool steep_v = (2 * fg <= hc) && (e != p_adj_v) &&
                 (d_px != p_adj_v || f != p_adj_v);
  bool steep_h = (2 * hc <= fg) && (e != p_adj_h);

  if (lr == 1 && lc == 0) {
    if (steep_v && steep_h) {
      out_col = blend75(cc, pe);
    } else if (steep_v) {
      out_col = cc;
    } else {
      out_col = blend50(cc, pe);
    }
    return true;
  }
  if (lr == 0 && lc == 1) {
    if (steep_v && steep_h) {
      out_col = blend75(cc, pe);
    } else if (steep_h) {
      out_col = cc;
    } else {
      out_col = blend50(cc, pe);
    }
    return true;
  }
  if (lr == 1 && lc == 1) {
    if (steep_v && steep_h) {
      out_col = blend50(cc, pe);
      return true;
    }
    return false;
  }
  if (lr == 2 && lc == 0) {
    if (steep_v && !steep_h) {
      out_col = blend50(cc, pe);
      return true;
    }
    return false;
  }
  if (lr == 0 && lc == 2) {
    if (!steep_v && steep_h) {
      out_col = blend50(cc, pe);
      return true;
    }
    return false;
  }
  return false;
}

uvec3 upscale_base_pixel(int sx, int sy, int sub_x, int sub_y) {
  uint e = sample_vram(sx, sy);
  uvec3 pe = fetch_palette(e);

  if (u_mode == 0 || u_mode == 1 || u_mode == 2) {
    return pe;
  }
  if (is_glyph_pixel(sx, sy)) {
    return pe;
  }

  if (u_mode == 3) {
    uint B = sample_vram_bg(sx, sy - 1, e);
    uint D = sample_vram_bg(sx - 1, sy, e);
    uint F = sample_vram_bg(sx + 1, sy, e);
    uint Hh = sample_vram_bg(sx, sy + 1, e);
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

  uint a = sample_vram_bg(sx - 1, sy - 1, e);
  uint b = sample_vram_bg(sx, sy - 1, e);
  uint c = sample_vram_bg(sx + 1, sy - 1, e);
  uint d_px = sample_vram_bg(sx - 1, sy, e);
  uint f = sample_vram_bg(sx + 1, sy, e);
  uint g = sample_vram_bg(sx - 1, sy + 1, e);
  uint h = sample_vram_bg(sx, sy + 1, e);
  uint i = sample_vram_bg(sx + 1, sy + 1, e);

  if (a == e && b == e && c == e && d_px == e &&
      f == e && g == e && h == e && i == e) {
    return pe;
  }
  if (is_checkerboard_dither(a, b, c, d_px, e, f, g, h, i)) {
    return pe;
  }

  ivec3 ce = ivec3(pe);
  if (u_mode == 4) {
    uvec3 cc = pe;
    int da, db;
    ivec3 c0, c1v, c2, c3;
    bool ed = false;
    if (sub_y == 0) {
      if (sub_x == 0) {
        ed = xbr_corner_eval(e, ce, a, d_px, b, g, c,
                             sample_vram_bg(sx - 2, sy - 1, e),
                             sample_vram_bg(sx - 2, sy, e),
                             sample_vram_bg(sx - 1, sy - 2, e),
                             sample_vram_bg(sx, sy - 2, e),
                             cc, da, db, c0, c1v, c2, c3);
      } else {
        ed = xbr_corner_eval(e, ce, c, f, b, i, a,
                             sample_vram_bg(sx + 2, sy - 1, e),
                             sample_vram_bg(sx + 2, sy, e),
                             sample_vram_bg(sx + 1, sy - 2, e),
                             sample_vram_bg(sx, sy - 2, e),
                             cc, da, db, c0, c1v, c2, c3);
      }
    } else {
      if (sub_x == 0) {
        ed = xbr_corner_eval(e, ce, g, d_px, h, a, i,
                             sample_vram_bg(sx - 2, sy + 1, e),
                             sample_vram_bg(sx - 2, sy, e),
                             sample_vram_bg(sx - 1, sy + 2, e),
                             sample_vram_bg(sx, sy + 2, e),
                             cc, da, db, c0, c1v, c2, c3);
      } else {
        ed = xbr_corner_eval(e, ce, i, f, h, c, g,
                             sample_vram_bg(sx + 2, sy + 1, e),
                             sample_vram_bg(sx + 2, sy, e),
                             sample_vram_bg(sx + 1, sy + 2, e),
                             sample_vram_bg(sx, sy + 2, e),
                             cc, da, db, c0, c1v, c2, c3);
      }
    }
    return ed ? blend50(pe, cc) : pe;
  }

  // Xbr4x: evaluate only the 1-2 corners that can write (sub_y, sub_x),
  // highest-priority (latest in tl -> tr -> bl -> br order) first.
  uvec3 res = pe;
  int idx = sub_y * 4 + sub_x;
  if (idx == 0) {
    if (eval_4x_corner_at(0, 0, 0, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
  } else if (idx == 1) {
    if (eval_4x_corner_at(1, 0, 2, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
    if (eval_4x_corner_at(0, 0, 1, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
  } else if (idx == 2) {
    if (eval_4x_corner_at(1, 0, 1, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
    if (eval_4x_corner_at(0, 0, 2, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
  } else if (idx == 3) {
    if (eval_4x_corner_at(1, 0, 0, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
  } else if (idx == 4) {
    if (eval_4x_corner_at(2, 2, 0, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
    if (eval_4x_corner_at(0, 1, 0, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
  } else if (idx == 5) {
    if (eval_4x_corner_at(0, 1, 1, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
  } else if (idx == 6) {
    if (eval_4x_corner_at(1, 1, 1, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
  } else if (idx == 7) {
    if (eval_4x_corner_at(3, 2, 0, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
    if (eval_4x_corner_at(1, 1, 0, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
  } else if (idx == 8) {
    if (eval_4x_corner_at(2, 1, 0, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
    if (eval_4x_corner_at(0, 2, 0, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
  } else if (idx == 9) {
    if (eval_4x_corner_at(2, 1, 1, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
  } else if (idx == 10) {
    if (eval_4x_corner_at(3, 1, 1, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
  } else if (idx == 11) {
    if (eval_4x_corner_at(3, 1, 0, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
    if (eval_4x_corner_at(1, 2, 0, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
  } else if (idx == 12) {
    if (eval_4x_corner_at(2, 0, 0, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
  } else if (idx == 13) {
    if (eval_4x_corner_at(3, 0, 2, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
    if (eval_4x_corner_at(2, 0, 1, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
  } else if (idx == 14) {
    if (eval_4x_corner_at(3, 0, 1, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
    if (eval_4x_corner_at(2, 0, 2, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
  } else {
    if (eval_4x_corner_at(3, 0, 0, sx, sy, e, pe, ce, a, b, c, d_px, f, g, h, i, res)) return res;
  }
  return pe;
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
  int shift = (u_scale == 4) ? 2 : ((u_scale == 2) ? 1 : 0);
  int mask = u_scale - 1;
  int sx = ox >> shift;
  int sy = oy >> shift;
  int sub_x = ox & mask;
  int sub_y = oy & mask;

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
uniform sampler2D u_overlay;
uniform int u_overlay_active;
in vec2 v_uv;
layout(location = 0) out vec4 frag_color;

void main() {
  vec3 base = (u_overlay_active == 2) ? vec3(0.0) : texture(u_frame, v_uv).rgb;
  if (u_overlay_active != 0) {
    vec4 ov = texture(u_overlay, v_uv);
    base = mix(base, ov.rgb, ov.a);
  }
  frag_color = vec4(base, 1.0);
}
)GLSL";
}

}  // namespace pal::gpu
