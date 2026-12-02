#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "gpu/gl_loader.h"
#include "gpu/gpu_frame_mailbox.h"

namespace pal::gpu {

// Two-pass OpenGL 3.3 Core GPU renderer:
//   Pass 1 (`prog_compose_`): Renders integer-exact 256-color Mode 13h
//     Nearest/Sharp2x/Sharp4x/Scale2x/Xbr2x/Xbr4x upscaling + optional
//     1280x800 4x Big5 text compositing into `fbo_composed_` (`tex_composed_`),
//     scissored strictly to dirty tile rects (+2 source-px xBR halo).
//   Pass 2 (`prog_present_`): Draws `tex_composed_` onto default framebuffer 0
//     inside the aspect-fitted 4:3 CRT or 16:10 viewport.
class GlRenderer {
 public:
  struct UploadResult {
    bool ok = false;
    bool recomposed = false;
    std::uint64_t uploaded_texels = 0;
  };

  GlRenderer() = default;
  ~GlRenderer();

  GlRenderer(const GlRenderer&) = delete;
  GlRenderer& operator=(const GlRenderer&) = delete;

  bool init(const GlProcs& procs, std::string* out_error = nullptr);
  void shutdown() noexcept;
  bool initialized() const noexcept { return initialized_; }

  void reset_tracking() noexcept;

  int composed_width() const noexcept { return composed_w_; }
  int composed_height() const noexcept { return composed_h_; }
  UpscaleMode composed_mode() const noexcept { return composed_mode_; }

  UploadResult upload_and_compose(
      const GpuFrameMailbox::Slot& slot,
      const std::array<std::uint32_t, 256>* palette_override = nullptr);

  // Uploads a new 24-bit smoothed palette (256x1 GL_RGBA8UI, 1 KB) and re-runs
  // Pass 1 on the existing VRAM/glyph textures for 60-144+ Hz smooth fades.
  bool recompose_with_palette(
      const std::array<std::uint32_t, 256>& palette_argb);

  // Uploads an optional RGBA/ARGB8888 host UI overlay (e.g., Fast-Travel
  // destination picker) composited during Pass 2 (`present`).
  bool upload_overlay(const std::uint32_t* argb, int w, int h);
  void set_overlay_visible(bool visible) noexcept {
    overlay_visible_ = visible;
  }
  bool overlay_visible() const noexcept { return overlay_visible_; }

  void present(int drawable_w, int drawable_h, int vp_x, int vp_y, int vp_w,
               int vp_h);

  bool readback_composed_argb(std::vector<std::uint32_t>& out) const;

 private:
  bool compile_program(const char* vert_src, const char* frag_src,
                       GLuint& out_prog, std::string* out_error);
  bool ensure_composed_target(int w, int h, UpscaleMode mode);
  bool ensure_text_texture();
  void update_composed_filter(UpscaleMode mode);
  std::uint64_t upload_subrects_or_full(
      GLuint tex, GLint unpack_align, GLint row_length, int full_w, int full_h,
      GLenum format, const void* pixels, std::uint64_t dirty_px,
      const std::vector<UpscaleDirtyRect>& rects);

  GlProcs gl_{};
  bool initialized_ = false;
  GLint max_tex_size_ = 4096;

  GLuint vao_ = 0;
  GLuint prog_compose_ = 0;
  GLuint prog_present_ = 0;

  GLint loc_comp_flip_y_ = -1;
  GLint loc_comp_vram_ = -1;
  GLint loc_comp_palette_tex_ = -1;
  GLint loc_comp_glyph_ = -1;
  GLint loc_comp_text_4x_ = -1;
  GLint loc_comp_src_size_ = -1;
  GLint loc_comp_mode_ = -1;
  GLint loc_comp_scale_ = -1;
  GLint loc_comp_glyph_active_ = -1;
  GLint loc_comp_text_active_ = -1;

  GLint loc_pres_flip_y_ = -1;
  GLint loc_pres_frame_ = -1;
  GLint loc_pres_overlay_ = -1;
  GLint loc_pres_overlay_active_ = -1;

  GLuint tex_vram_ = 0;
  GLuint tex_palette_ = 0;  // 256x1 GL_RGBA8UI
  GLuint tex_glyph_ = 0;
  GLuint tex_text_4x_ = 0;
  GLuint tex_dummy_rgba8ui_ = 0;
  GLuint tex_overlay_ = 0;
  int overlay_w_ = 0;
  int overlay_h_ = 0;
  bool overlay_visible_ = false;

  GLuint tex_composed_ = 0;
  GLuint fbo_composed_ = 0;
  int composed_w_ = 0;
  int composed_h_ = 0;
  UpscaleMode composed_mode_ = UpscaleMode::Sharp4x;

  int uploaded_src_w_ = 0;
  int uploaded_src_h_ = 0;
  std::uint64_t uploaded_vram_gen_ = 0;
  std::array<std::uint32_t, 256> uploaded_palette_argb_{};
  bool uploaded_palette_valid_ = false;
  bool last_use_text_ = false;
  std::uint64_t uploaded_glyph_gen_ = 0;
  std::uint64_t uploaded_text_epoch_ = 0;
  std::uint64_t uploaded_text_gen_ = 0;
  std::uint64_t composed_gen_ = 0;

  // Cached Pass 1 uniform values to avoid redundant glUniform* calls.
  int cached_u_src_w_ = -1;
  int cached_u_src_h_ = -1;
  int cached_u_mode_ = -1;
  int cached_u_scale_ = -1;
  int cached_u_glyph_active_ = -1;
  int cached_u_text_active_ = -1;

  std::vector<UpscaleDirtyRect> rect_buf_;
};

}  // namespace pal::gpu
