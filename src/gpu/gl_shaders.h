#pragma once

namespace pal::gpu {

// Vendor-neutral OpenGL 3.3 Core GLSL sources (`#version 330 core`).
// Uses a 256x1 GL_RGBA8UI palette texture (avoiding OpenGL 3.3's 1024-component
// uniform floor) and integer arithmetic matching the CPU/AVX2 reference
// bit-for-bit across Nearest/Sharp2x/Sharp4x/Scale2x/Xbr2x/Xbr4x + 4x Big5 text overlay.
const char* fullscreen_vertex_shader_src() noexcept;
const char* upscale_composite_fragment_shader_src() noexcept;
const char* present_fragment_shader_src() noexcept;

}  // namespace pal::gpu
