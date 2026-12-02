#include "gpu/gl_renderer.h"

#include <algorithm>
#include <array>
#include <cstring>

#include "gpu/gl_shaders.h"

namespace pal::gpu {

GlRenderer::~GlRenderer() { shutdown(); }

bool GlRenderer::compile_program(const char* vert_src, const char* frag_src,
                                 GLuint& out_prog, std::string* out_error) {
  out_prog = 0;
  auto compile_stage = [&](GLenum type, const char* src, GLuint& sh) -> bool {
    sh = gl_.CreateShader(type);
    if (sh == 0u) {
      if (out_error != nullptr) *out_error = "glCreateShader returned 0";
      return false;
    }
    gl_.ShaderSource(sh, 1, &src, nullptr);
    gl_.CompileShader(sh);
    GLint ok = 0;
    gl_.GetShaderiv(sh, kGlCompileStatus, &ok);
    if (ok == 0) {
      if (out_error != nullptr) {
        GLint len = 0;
        gl_.GetShaderiv(sh, kGlInfoLogLength, &len);
        std::string log(static_cast<std::size_t>(std::max(len, 1)), '\0');
        gl_.GetShaderInfoLog(sh, static_cast<GLsizei>(log.size()), nullptr,
                             log.data());
        *out_error = std::string("Shader compile failed: ") + log.c_str();
      }
      gl_.DeleteShader(sh);
      sh = 0u;
      return false;
    }
    return true;
  };

  GLuint vs = 0;
  GLuint fs = 0;
  if (!compile_stage(kGlVertexShader, vert_src, vs)) {
    return false;
  }
  if (!compile_stage(kGlFragmentShader, frag_src, fs)) {
    gl_.DeleteShader(vs);
    return false;
  }

  const GLuint prog = gl_.CreateProgram();
  if (prog == 0u) {
    gl_.DeleteShader(vs);
    gl_.DeleteShader(fs);
    if (out_error != nullptr) *out_error = "glCreateProgram returned 0";
    return false;
  }
  gl_.AttachShader(prog, vs);
  gl_.AttachShader(prog, fs);
  gl_.LinkProgram(prog);
  gl_.DeleteShader(vs);
  gl_.DeleteShader(fs);

  GLint linked = 0;
  gl_.GetProgramiv(prog, kGlLinkStatus, &linked);
  if (linked == 0) {
    if (out_error != nullptr) {
      GLint len = 0;
      gl_.GetProgramiv(prog, kGlInfoLogLength, &len);
      std::string log(static_cast<std::size_t>(std::max(len, 1)), '\0');
      gl_.GetProgramInfoLog(prog, static_cast<GLsizei>(log.size()), nullptr,
                            log.data());
      *out_error = std::string("Program link failed: ") + log.c_str();
    }
    gl_.DeleteProgram(prog);
    return false;
  }

  out_prog = prog;
  return true;
}

bool GlRenderer::init(const GlProcs& procs, std::string* out_error) {
  shutdown();
  gl_ = procs;

  max_tex_size_ = 0;
  gl_.GetIntegerv(kGlMaxTextureSize, &max_tex_size_);
  if (max_tex_size_ < 2048) {
    if (out_error != nullptr) {
      *out_error = "GL_MAX_TEXTURE_SIZE < 2048";
    }
    return false;
  }

  if (!compile_program(fullscreen_vertex_shader_src(),
                       upscale_composite_fragment_shader_src(), prog_compose_,
                       out_error)) {
    shutdown();
    return false;
  }
  if (!compile_program(fullscreen_vertex_shader_src(),
                       present_fragment_shader_src(), prog_present_,
                       out_error)) {
    shutdown();
    return false;
  }

  gl_.GenVertexArrays(1, &vao_);
  gl_.GenFramebuffers(1, &fbo_composed_);
  if (vao_ == 0u || fbo_composed_ == 0u) {
    if (out_error != nullptr) *out_error = "Failed to allocate GL VAO/FBO";
    shutdown();
    return false;
  }

  auto init_int_tex = [&](GLuint& tex, GLint internal_fmt, GLsizei w, GLsizei h,
                          GLenum fmt, GLenum type, const void* zero_data,
                          GLint unpack_align) {
    gl_.GenTextures(1, &tex);
    gl_.BindTexture(kGlTexture2D, tex);
    gl_.TexParameteri(kGlTexture2D, kGlTextureMinFilter,
                      static_cast<GLint>(kGlNearest));
    gl_.TexParameteri(kGlTexture2D, kGlTextureMagFilter,
                      static_cast<GLint>(kGlNearest));
    gl_.TexParameteri(kGlTexture2D, kGlTextureWrapS,
                      static_cast<GLint>(kGlClampToEdge));
    gl_.TexParameteri(kGlTexture2D, kGlTextureWrapT,
                      static_cast<GLint>(kGlClampToEdge));
    gl_.PixelStorei(kGlUnpackAlignment, unpack_align);
    gl_.PixelStorei(kGlUnpackRowLength, 0);
    gl_.PixelStorei(kGlUnpackSkipPixels, 0);
    gl_.PixelStorei(kGlUnpackSkipRows, 0);
    gl_.TexImage2D(kGlTexture2D, 0, internal_fmt, w, h, 0, fmt, type,
                   zero_data);
  };

  std::vector<std::uint8_t> zero_vram(VgaMode13Video::kVisibleBytes, 0u);
  std::array<std::uint32_t, 256> zero_pal{};
  const std::uint32_t zero_u32 = 0u;

  while (gl_.GetError() != kGlNoError) {
  }

  init_int_tex(tex_vram_, static_cast<GLint>(kGlR8ui), VgaMode13Video::kWidth,
               VgaMode13Video::kHeight, kGlRedInteger, kGlUnsignedByte,
               zero_vram.data(), 1);
  init_int_tex(tex_palette_, static_cast<GLint>(kGlRgba8ui), 256, 1,
               kGlRgbaInteger, kGlUnsignedByte, zero_pal.data(), 4);
  init_int_tex(tex_glyph_, static_cast<GLint>(kGlR8ui), VgaMode13Video::kWidth,
               VgaMode13Video::kHeight, kGlRedInteger, kGlUnsignedByte,
               zero_vram.data(), 1);
  init_int_tex(tex_dummy_rgba8ui_, static_cast<GLint>(kGlRgba8ui), 1, 1,
               kGlRgbaInteger, kGlUnsignedByte, &zero_u32, 4);
  gl_.PixelStorei(kGlUnpackAlignment, 4);

  if (gl_.GetError() != kGlNoError || tex_vram_ == 0u || tex_palette_ == 0u ||
      tex_glyph_ == 0u || tex_dummy_rgba8ui_ == 0u) {
    if (out_error != nullptr) {
      *out_error = "Failed to create base integer textures";
    }
    shutdown();
    return false;
  }

  loc_comp_flip_y_ = gl_.GetUniformLocation(prog_compose_, "u_flip_y");
  loc_comp_vram_ = gl_.GetUniformLocation(prog_compose_, "u_vram");
  loc_comp_palette_tex_ =
      gl_.GetUniformLocation(prog_compose_, "u_palette_tex");
  loc_comp_glyph_ = gl_.GetUniformLocation(prog_compose_, "u_glyph");
  loc_comp_text_4x_ = gl_.GetUniformLocation(prog_compose_, "u_text_4x");
  loc_comp_src_size_ = gl_.GetUniformLocation(prog_compose_, "u_src_size");
  loc_comp_mode_ = gl_.GetUniformLocation(prog_compose_, "u_mode");
  loc_comp_scale_ = gl_.GetUniformLocation(prog_compose_, "u_scale");
  loc_comp_glyph_active_ =
      gl_.GetUniformLocation(prog_compose_, "u_glyph_active");
  loc_comp_text_active_ =
      gl_.GetUniformLocation(prog_compose_, "u_text_active");

  gl_.UseProgram(prog_compose_);
  gl_.Uniform1i(loc_comp_flip_y_, 0);
  gl_.Uniform1i(loc_comp_vram_, 0);
  gl_.Uniform1i(loc_comp_palette_tex_, 1);
  gl_.Uniform1i(loc_comp_glyph_, 2);
  gl_.Uniform1i(loc_comp_text_4x_, 3);

  loc_pres_flip_y_ = gl_.GetUniformLocation(prog_present_, "u_flip_y");
  loc_pres_frame_ = gl_.GetUniformLocation(prog_present_, "u_frame");
  loc_pres_overlay_ = gl_.GetUniformLocation(prog_present_, "u_overlay");
  loc_pres_overlay_active_ =
      gl_.GetUniformLocation(prog_present_, "u_overlay_active");
  gl_.UseProgram(prog_present_);
  gl_.Uniform1i(loc_pres_flip_y_, 1);
  gl_.Uniform1i(loc_pres_frame_, 0);
  if (loc_pres_overlay_ >= 0) {
    gl_.Uniform1i(loc_pres_overlay_, 1);
  }
  if (loc_pres_overlay_active_ >= 0) {
    gl_.Uniform1i(loc_pres_overlay_active_, 0);
  }
  gl_.UseProgram(0u);

  reset_tracking();
  initialized_ = true;
  return true;
}

void GlRenderer::reset_tracking() noexcept {
  uploaded_src_w_ = 0;
  uploaded_src_h_ = 0;
  uploaded_vram_gen_ = 0;
  uploaded_palette_valid_ = false;
  last_use_text_ = false;
  uploaded_glyph_gen_ = 0;
  uploaded_text_epoch_ = 0;
  uploaded_text_gen_ = 0;
  composed_gen_ = 0;
  cached_u_src_w_ = -1;
  cached_u_src_h_ = -1;
  cached_u_mode_ = -1;
  cached_u_scale_ = -1;
  cached_u_glyph_active_ = -1;
  cached_u_text_active_ = -1;
}

void GlRenderer::shutdown() noexcept {
  if (gl_.DeleteTextures != nullptr) {
    const GLuint texs[] = {tex_vram_,     tex_palette_,      tex_glyph_,
                           tex_text_4x_,  tex_composed_,     tex_overlay_,
                           tex_dummy_rgba8ui_};
    for (GLuint t : texs) {
      if (t != 0u) {
        gl_.DeleteTextures(1, &t);
      }
    }
  }
  tex_vram_ = 0;
  tex_palette_ = 0;
  tex_glyph_ = 0;
  tex_text_4x_ = 0;
  tex_composed_ = 0;
  tex_overlay_ = 0;
  tex_dummy_rgba8ui_ = 0;
  overlay_w_ = 0;
  overlay_h_ = 0;
  overlay_visible_ = false;
  loc_pres_overlay_ = -1;
  loc_pres_overlay_active_ = -1;

  if (fbo_composed_ != 0u && gl_.DeleteFramebuffers != nullptr) {
    gl_.DeleteFramebuffers(1, &fbo_composed_);
  }
  fbo_composed_ = 0;
  composed_w_ = 0;
  composed_h_ = 0;

  if (vao_ != 0u && gl_.DeleteVertexArrays != nullptr) {
    gl_.DeleteVertexArrays(1, &vao_);
  }
  vao_ = 0;

  if (prog_compose_ != 0u && gl_.DeleteProgram != nullptr) {
    gl_.DeleteProgram(prog_compose_);
  }
  prog_compose_ = 0;
  if (prog_present_ != 0u && gl_.DeleteProgram != nullptr) {
    gl_.DeleteProgram(prog_present_);
  }
  prog_present_ = 0;

  reset_tracking();
  initialized_ = false;
}

void GlRenderer::update_composed_filter(UpscaleMode mode) {
  if (tex_composed_ == 0u) {
    return;
  }
  const GLint filter = static_cast<GLint>(
      (mode == UpscaleMode::Nearest) ? kGlNearest : kGlLinear);
  gl_.BindTexture(kGlTexture2D, tex_composed_);
  gl_.TexParameteri(kGlTexture2D, kGlTextureMinFilter, filter);
  gl_.TexParameteri(kGlTexture2D, kGlTextureMagFilter, filter);
}

bool GlRenderer::ensure_composed_target(int w, int h, UpscaleMode mode) {
  if (w <= 0 || h <= 0 || w > max_tex_size_ || h > max_tex_size_) {
    return false;
  }
  if (tex_composed_ != 0u && composed_w_ == w && composed_h_ == h) {
    if (composed_mode_ != mode) {
      composed_mode_ = mode;
      update_composed_filter(mode);
      composed_gen_ = 0u;
    }
    return true;
  }

  while (gl_.GetError() != kGlNoError) {
  }

  if (tex_composed_ == 0u) {
    gl_.GenTextures(1, &tex_composed_);
    if (tex_composed_ == 0u) {
      return false;
    }
  }
  gl_.BindTexture(kGlTexture2D, tex_composed_);
  gl_.TexParameteri(kGlTexture2D, kGlTextureWrapS,
                    static_cast<GLint>(kGlClampToEdge));
  gl_.TexParameteri(kGlTexture2D, kGlTextureWrapT,
                    static_cast<GLint>(kGlClampToEdge));
  update_composed_filter(mode);
  gl_.TexImage2D(kGlTexture2D, 0, static_cast<GLint>(kGlRgba8), w, h, 0, kGlRgba,
                 kGlUnsignedByte, nullptr);
  if (gl_.GetError() != kGlNoError) {
    gl_.DeleteTextures(1, &tex_composed_);
    tex_composed_ = 0;
    composed_w_ = 0;
    composed_h_ = 0;
    return false;
  }

  gl_.BindFramebuffer(kGlFramebuffer, fbo_composed_);
  gl_.FramebufferTexture2D(kGlFramebuffer, kGlColorAttachment0, kGlTexture2D,
                           tex_composed_, 0);
  const GLenum status = gl_.CheckFramebufferStatus(kGlFramebuffer);
  gl_.BindFramebuffer(kGlFramebuffer, 0u);
  if (status != kGlFramebufferComplete) {
    gl_.DeleteTextures(1, &tex_composed_);
    tex_composed_ = 0;
    composed_w_ = 0;
    composed_h_ = 0;
    return false;
  }

  composed_w_ = w;
  composed_h_ = h;
  composed_mode_ = mode;
  composed_gen_ = 0u;
  return true;
}

bool GlRenderer::ensure_text_texture() {
  if (tex_text_4x_ != 0u) {
    return true;
  }
  while (gl_.GetError() != kGlNoError) {
  }
  gl_.GenTextures(1, &tex_text_4x_);
  if (tex_text_4x_ == 0u) {
    return false;
  }
  gl_.BindTexture(kGlTexture2D, tex_text_4x_);
  gl_.TexParameteri(kGlTexture2D, kGlTextureMinFilter,
                    static_cast<GLint>(kGlNearest));
  gl_.TexParameteri(kGlTexture2D, kGlTextureMagFilter,
                    static_cast<GLint>(kGlNearest));
  gl_.TexParameteri(kGlTexture2D, kGlTextureWrapS,
                    static_cast<GLint>(kGlClampToEdge));
  gl_.TexParameteri(kGlTexture2D, kGlTextureWrapT,
                    static_cast<GLint>(kGlClampToEdge));
  gl_.TexImage2D(kGlTexture2D, 0, static_cast<GLint>(kGlRgba8ui),
                 GpuFrameMailbox::kTextCanvasW, GpuFrameMailbox::kTextCanvasH,
                 0, kGlRgbaInteger, kGlUnsignedByte, nullptr);
  if (gl_.GetError() != kGlNoError) {
    while (gl_.GetError() != kGlNoError) {
    }
    gl_.DeleteTextures(1, &tex_text_4x_);
    tex_text_4x_ = 0u;
    return false;
  }
  uploaded_text_gen_ = 0u;
  return true;
}

std::uint64_t GlRenderer::upload_subrects_or_full(
    GLuint tex, GLint unpack_align, GLint row_length, int full_w, int full_h,
    GLenum format, const void* pixels, std::uint64_t dirty_px,
    const std::vector<UpscaleDirtyRect>& rects) {
  gl_.BindTexture(kGlTexture2D, tex);
  gl_.PixelStorei(kGlUnpackAlignment, unpack_align);
  gl_.PixelStorei(kGlUnpackRowLength, row_length);
  const std::uint64_t full_px =
      static_cast<std::uint64_t>(full_w) * static_cast<std::uint64_t>(full_h);
  std::uint64_t uploaded = 0;
  if (dirty_px * 10u > full_px * 6u) {
    gl_.PixelStorei(kGlUnpackSkipPixels, 0);
    gl_.PixelStorei(kGlUnpackSkipRows, 0);
    gl_.TexSubImage2D(kGlTexture2D, 0, 0, 0, full_w, full_h, format,
                      kGlUnsignedByte, pixels);
    uploaded = full_px;
  } else {
    for (const UpscaleDirtyRect& r : rects) {
      gl_.PixelStorei(kGlUnpackSkipPixels, r.x);
      gl_.PixelStorei(kGlUnpackSkipRows, r.y);
      gl_.TexSubImage2D(kGlTexture2D, 0, r.x, r.y, r.w, r.h, format,
                        kGlUnsignedByte, pixels);
    }
    uploaded = dirty_px;
  }
  gl_.PixelStorei(kGlUnpackRowLength, 0);
  gl_.PixelStorei(kGlUnpackSkipPixels, 0);
  gl_.PixelStorei(kGlUnpackSkipRows, 0);
  if (unpack_align != 4) {
    gl_.PixelStorei(kGlUnpackAlignment, 4);
  }
  return uploaded;
}

GlRenderer::UploadResult GlRenderer::upload_and_compose(
    const GpuFrameMailbox::Slot& slot,
    const std::array<std::uint32_t, 256>* palette_override) {
  UploadResult res{};
  if (!initialized_) {
    return res;
  }
  if (!ensure_composed_target(slot.out_w, slot.out_h, slot.mode)) {
    return res;
  }

  if (slot.src_w != uploaded_src_w_ || slot.src_h != uploaded_src_h_) {
    uploaded_src_w_ = slot.src_w;
    uploaded_src_h_ = slot.src_h;
    uploaded_vram_gen_ = 0u;
    uploaded_glyph_gen_ = 0u;
    composed_gen_ = 0u;
  }

  constexpr int tiles_x = VgaMode13Video::kTilesX;
  constexpr int tiles_y = VgaMode13Video::kTilesY;

  // 1) Incremental 320x200 Mode 13h VRAM upload (GL_R8UI).
  const std::uint64_t vram_px = GpuFrameMailbox::changed_tile_rects(
      slot.vram_tile_gen, uploaded_vram_gen_, tiles_x, tiles_y,
      VgaMode13Video::kTileSize, slot.src_w, slot.src_h, 0, rect_buf_);
  if (!rect_buf_.empty()) {
    res.uploaded_texels += upload_subrects_or_full(
        tex_vram_, 1, VgaMode13Video::kWidth, slot.src_w, slot.src_h,
        kGlRedInteger, slot.vram.data(), vram_px, rect_buf_);
    uploaded_vram_gen_ = slot.gen;
  }

  // 2) 256x1 Palette texture upload (GL_RGBA8UI, 1024 bytes when changed).
  const auto& eff_palette =
      (palette_override != nullptr) ? *palette_override : slot.palette_argb;
  const bool pal_dirty = !uploaded_palette_valid_ || composed_gen_ == 0u ||
                         eff_palette != uploaded_palette_argb_;
  if (pal_dirty) {
    gl_.ActiveTexture(kGlTexture0);
    gl_.BindTexture(kGlTexture2D, tex_palette_);
    gl_.PixelStorei(kGlUnpackAlignment, 4);
    gl_.PixelStorei(kGlUnpackRowLength, 0);
    gl_.PixelStorei(kGlUnpackSkipPixels, 0);
    gl_.PixelStorei(kGlUnpackSkipRows, 0);
    gl_.TexSubImage2D(kGlTexture2D, 0, 0, 0, 256, 1, kGlRgbaInteger,
                      kGlUnsignedByte, eff_palette.data());
    res.uploaded_texels += 256u;
    uploaded_palette_argb_ = eff_palette;
    uploaded_palette_valid_ = true;
  }

  // 3) Incremental 320x200 per-pixel glyph mask upload (GL_R8UI).
  if (slot.glyph_active) {
    const std::uint64_t glyph_px = GpuFrameMailbox::changed_tile_rects(
        slot.glyph_tile_gen, uploaded_glyph_gen_, tiles_x, tiles_y,
        VgaMode13Video::kTileSize, slot.src_w, slot.src_h, 0, rect_buf_);
    if (!rect_buf_.empty()) {
      res.uploaded_texels += upload_subrects_or_full(
          tex_glyph_, 1, VgaMode13Video::kWidth, slot.src_w, slot.src_h,
          kGlRedInteger, slot.glyph_mask.data(), glyph_px, rect_buf_);
      uploaded_glyph_gen_ = slot.gen;
    }
  }

  // 4) Optional 1280x800 4x Big5 text overlay upload (GL_RGBA8UI).
  bool use_text = slot.text_active;
  if (use_text) {
    if (!ensure_text_texture()) {
      use_text = false;
    } else {
      if (slot.text_epoch != uploaded_text_epoch_) {
        uploaded_text_epoch_ = slot.text_epoch;
        uploaded_text_gen_ = 0u;
      }
      constexpr int kTextTilePx =
          VgaMode13Video::kTileSize * GpuFrameMailbox::kTextScale;  // 64
      const std::uint64_t text_px = GpuFrameMailbox::changed_tile_rects(
          slot.text_tile_gen, uploaded_text_gen_, tiles_x, tiles_y, kTextTilePx,
          GpuFrameMailbox::kTextCanvasW, GpuFrameMailbox::kTextCanvasH, 0,
          rect_buf_);
      if (!rect_buf_.empty() && !slot.text_4x_argb.empty()) {
        res.uploaded_texels += upload_subrects_or_full(
            tex_text_4x_, 4, GpuFrameMailbox::kTextCanvasW,
            GpuFrameMailbox::kTextCanvasW, GpuFrameMailbox::kTextCanvasH,
            kGlRgbaInteger, slot.text_4x_argb.data(), text_px, rect_buf_);
        uploaded_text_gen_ = slot.gen;
      }
    }
  }

  // 5) Decide Pass 1 recompose region (full vs scissored dirty rects + 2px halo).
  bool need_full_compose = pal_dirty || composed_gen_ == 0u ||
                           slot.full_recompose_gen > composed_gen_ ||
                           use_text != last_use_text_;
  if (!need_full_compose) {
    const int out_tile_px = VgaMode13Video::kTileSize * slot.scale;
    const int halo_px = (slot.mode == UpscaleMode::Nearest ||
                         slot.mode == UpscaleMode::Sharp2x ||
                         slot.mode == UpscaleMode::Sharp4x)
                            ? 0
                            : (2 * slot.scale);
    const std::uint64_t comp_px = GpuFrameMailbox::changed_tile_rects(
        slot.compose_tile_gen, composed_gen_, tiles_x, tiles_y, out_tile_px,
        slot.out_w, slot.out_h, halo_px, rect_buf_);
    if (rect_buf_.empty()) {
      res.ok = true;
      res.recomposed = false;
      return res;
    }
    const std::uint64_t full_out_px =
        static_cast<std::uint64_t>(slot.out_w) *
        static_cast<std::uint64_t>(slot.out_h);
    if (comp_px * 10u > full_out_px * 6u) {
      need_full_compose = true;
    }
  }

  // 6) Pass 1: Upscale + 4x Big5 Text Composite into `fbo_composed_`.
  gl_.BindFramebuffer(kGlFramebuffer, fbo_composed_);
  gl_.Viewport(0, 0, slot.out_w, slot.out_h);
  gl_.UseProgram(prog_compose_);

  const int mode_int = static_cast<int>(slot.mode);
  const int glyph_active_int = slot.glyph_active ? 1 : 0;
  const int text_active_int = use_text ? 1 : 0;
  if (slot.src_w != cached_u_src_w_ || slot.src_h != cached_u_src_h_) {
    gl_.Uniform2i(loc_comp_src_size_, slot.src_w, slot.src_h);
    cached_u_src_w_ = slot.src_w;
    cached_u_src_h_ = slot.src_h;
  }
  if (mode_int != cached_u_mode_) {
    gl_.Uniform1i(loc_comp_mode_, static_cast<GLint>(mode_int));
    cached_u_mode_ = mode_int;
  }
  if (slot.scale != cached_u_scale_) {
    gl_.Uniform1i(loc_comp_scale_, slot.scale);
    cached_u_scale_ = slot.scale;
  }
  if (glyph_active_int != cached_u_glyph_active_) {
    gl_.Uniform1i(loc_comp_glyph_active_, glyph_active_int);
    cached_u_glyph_active_ = glyph_active_int;
  }
  if (text_active_int != cached_u_text_active_) {
    gl_.Uniform1i(loc_comp_text_active_, text_active_int);
    cached_u_text_active_ = text_active_int;
  }

  gl_.ActiveTexture(kGlTexture0 + 0u);
  gl_.BindTexture(kGlTexture2D, tex_vram_);
  gl_.ActiveTexture(kGlTexture0 + 1u);
  gl_.BindTexture(kGlTexture2D, tex_palette_);
  gl_.ActiveTexture(kGlTexture0 + 2u);
  gl_.BindTexture(kGlTexture2D, tex_glyph_);
  gl_.ActiveTexture(kGlTexture0 + 3u);
  gl_.BindTexture(kGlTexture2D, use_text ? tex_text_4x_ : tex_dummy_rgba8ui_);
  gl_.ActiveTexture(kGlTexture0);

  gl_.BindVertexArray(vao_);
  if (need_full_compose) {
    gl_.Disable(kGlScissorTest);
    gl_.DrawArrays(kGlTriangles, 0, 3);
  } else {
    gl_.Enable(kGlScissorTest);
    for (const UpscaleDirtyRect& r : rect_buf_) {
      gl_.Scissor(r.x, r.y, r.w, r.h);
      gl_.DrawArrays(kGlTriangles, 0, 3);
    }
    gl_.Disable(kGlScissorTest);
  }

  gl_.BindVertexArray(0u);
  gl_.UseProgram(0u);
  gl_.BindFramebuffer(kGlFramebuffer, 0u);

  last_use_text_ = use_text;
  composed_gen_ = slot.gen;
  res.ok = true;
  res.recomposed = true;
  return res;
}

bool GlRenderer::recompose_with_palette(
    const std::array<std::uint32_t, 256>& palette_argb) {
  if (!initialized_ || composed_gen_ == 0u || composed_w_ <= 0 ||
      composed_h_ <= 0 || tex_composed_ == 0u || fbo_composed_ == 0u ||
      cached_u_src_w_ <= 0 || cached_u_src_h_ <= 0 || cached_u_scale_ <= 0 ||
      cached_u_mode_ < 0 || cached_u_glyph_active_ < 0 ||
      cached_u_text_active_ < 0) {
    return false;
  }
  if (uploaded_palette_valid_ && palette_argb == uploaded_palette_argb_) {
    return false;
  }
  gl_.ActiveTexture(kGlTexture0);
  gl_.BindTexture(kGlTexture2D, tex_palette_);
  gl_.PixelStorei(kGlUnpackAlignment, 4);
  gl_.PixelStorei(kGlUnpackRowLength, 0);
  gl_.PixelStorei(kGlUnpackSkipPixels, 0);
  gl_.PixelStorei(kGlUnpackSkipRows, 0);
  gl_.TexSubImage2D(kGlTexture2D, 0, 0, 0, 256, 1, kGlRgbaInteger,
                    kGlUnsignedByte, palette_argb.data());
  uploaded_palette_argb_ = palette_argb;
  uploaded_palette_valid_ = true;

  gl_.BindFramebuffer(kGlFramebuffer, fbo_composed_);
  gl_.Viewport(0, 0, composed_w_, composed_h_);
  gl_.UseProgram(prog_compose_);
  gl_.ActiveTexture(kGlTexture0 + 0u);
  gl_.BindTexture(kGlTexture2D, tex_vram_);
  gl_.ActiveTexture(kGlTexture0 + 1u);
  gl_.BindTexture(kGlTexture2D, tex_palette_);
  gl_.ActiveTexture(kGlTexture0 + 2u);
  gl_.BindTexture(kGlTexture2D, tex_glyph_);
  gl_.ActiveTexture(kGlTexture0 + 3u);
  gl_.BindTexture(kGlTexture2D,
                  last_use_text_ ? tex_text_4x_ : tex_dummy_rgba8ui_);
  gl_.ActiveTexture(kGlTexture0);
  gl_.BindVertexArray(vao_);
  gl_.Disable(kGlScissorTest);
  gl_.DrawArrays(kGlTriangles, 0, 3);
  gl_.BindVertexArray(0u);
  gl_.UseProgram(0u);
  gl_.BindFramebuffer(kGlFramebuffer, 0u);
  return true;
}

bool GlRenderer::upload_overlay(const std::uint32_t* argb, int w, int h) {
  if (!initialized_ || argb == nullptr || w <= 0 || h <= 0 ||
      w > max_tex_size_ || h > max_tex_size_) {
    return false;
  }
  while (gl_.GetError() != kGlNoError) {
  }
  const bool need_alloc =
      (tex_overlay_ == 0u || overlay_w_ != w || overlay_h_ != h);
  if (tex_overlay_ == 0u) {
    gl_.GenTextures(1, &tex_overlay_);
    if (tex_overlay_ == 0u) {
      overlay_visible_ = false;
      return false;
    }
  }
  gl_.ActiveTexture(kGlTexture0);
  gl_.BindTexture(kGlTexture2D, tex_overlay_);
  gl_.PixelStorei(kGlUnpackAlignment, 4);
  gl_.PixelStorei(kGlUnpackRowLength, 0);
  gl_.PixelStorei(kGlUnpackSkipPixels, 0);
  gl_.PixelStorei(kGlUnpackSkipRows, 0);
  if (need_alloc) {
    gl_.TexParameteri(kGlTexture2D, kGlTextureMinFilter,
                      static_cast<GLint>(kGlLinear));
    gl_.TexParameteri(kGlTexture2D, kGlTextureMagFilter,
                      static_cast<GLint>(kGlLinear));
    gl_.TexParameteri(kGlTexture2D, kGlTextureWrapS,
                      static_cast<GLint>(kGlClampToEdge));
    gl_.TexParameteri(kGlTexture2D, kGlTextureWrapT,
                      static_cast<GLint>(kGlClampToEdge));
    gl_.TexImage2D(kGlTexture2D, 0, static_cast<GLint>(kGlRgba8), w, h, 0,
                   kGlBgra, kGlUnsignedByte, argb);
  } else {
    gl_.TexSubImage2D(kGlTexture2D, 0, 0, 0, w, h, kGlBgra, kGlUnsignedByte,
                      argb);
  }
  if (gl_.GetError() != kGlNoError) {
    while (gl_.GetError() != kGlNoError) {
    }
    if (need_alloc && tex_overlay_ != 0u) {
      gl_.DeleteTextures(1, &tex_overlay_);
      tex_overlay_ = 0u;
      overlay_w_ = 0;
      overlay_h_ = 0;
      overlay_visible_ = false;
    }
    return false;
  }
  overlay_w_ = w;
  overlay_h_ = h;
  return true;
}

void GlRenderer::present(int drawable_w, int drawable_h, int vp_x, int vp_y,
                         int vp_w, int vp_h) {
  if (!initialized_ || drawable_w <= 0 || drawable_h <= 0) {
    return;
  }
  gl_.BindFramebuffer(kGlFramebuffer, 0u);
  gl_.Disable(kGlScissorTest);
  gl_.Viewport(0, 0, drawable_w, drawable_h);
  gl_.ClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  gl_.Clear(kGlColorBufferBit);

  const bool draw_overlay = overlay_visible_ && tex_overlay_ != 0u &&
                            overlay_w_ > 0 && overlay_h_ > 0;
  if ((tex_composed_ != 0u || draw_overlay) && vp_w > 0 && vp_h > 0) {
    const int gl_y = drawable_h - (vp_y + vp_h);
    gl_.Viewport(vp_x, gl_y, vp_w, vp_h);
    gl_.UseProgram(prog_present_);
    gl_.ActiveTexture(kGlTexture0);
    gl_.BindTexture(kGlTexture2D,
                    tex_composed_ != 0u ? tex_composed_ : tex_overlay_);
    // Always bind a valid GL_RGBA8 texture to unit 1 so floating-point
    // `sampler2D u_overlay` never sees Pass 1's integer `tex_palette_`.
    gl_.ActiveTexture(kGlTexture0 + 1u);
    gl_.BindTexture(kGlTexture2D, draw_overlay ? tex_overlay_ : tex_composed_);
    gl_.ActiveTexture(kGlTexture0);
    if (loc_pres_overlay_active_ >= 0) {
      const GLint ov_mode = draw_overlay ? (tex_composed_ != 0u ? 1 : 2) : 0;
      gl_.Uniform1i(loc_pres_overlay_active_, ov_mode);
    }
    gl_.BindVertexArray(vao_);
    gl_.DrawArrays(kGlTriangles, 0, 3);
    gl_.BindVertexArray(0u);
    gl_.UseProgram(0u);
  }
}

bool GlRenderer::readback_composed_argb(
    std::vector<std::uint32_t>& out) const {
  if (!initialized_ || fbo_composed_ == 0u || tex_composed_ == 0u ||
      composed_w_ <= 0 || composed_h_ <= 0) {
    return false;
  }
  while (gl_.GetError() != kGlNoError) {
  }
  out.resize(static_cast<std::size_t>(composed_w_) *
             static_cast<std::size_t>(composed_h_));
  gl_.BindFramebuffer(kGlFramebuffer, fbo_composed_);
  gl_.PixelStorei(kGlPackAlignment, 4);
  gl_.PixelStorei(kGlPackRowLength, 0);
  gl_.ReadPixels(0, 0, composed_w_, composed_h_, kGlBgra, kGlUnsignedByte,
                 out.data());
  gl_.BindFramebuffer(kGlFramebuffer, 0u);
  bool ok = true;
  while (gl_.GetError() != kGlNoError) {
    ok = false;
  }
  return ok;
}

}  // namespace pal::gpu
