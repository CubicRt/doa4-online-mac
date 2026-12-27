// Build-time compiled Tier 1 SM5_1 DXBC shader accessors and uniform layouts for SDL_GPU.
#pragma once

#include <cstddef>
#include <cstdint>

#include "render/doa4_native_2d.h"

#ifdef _WIN32
#include "doa4_native_shaders_dxbc.h"
#endif

namespace doa4::native_render {

struct ShaderBytecode {
  const uint8_t* data = nullptr;
  size_t size = 0;
  uint32_t num_samplers = 0;
  uint32_t num_uniform_buffers = 0;
};

struct Blit2DVsUniforms {
  float mvp_rows[16];  // row0..row3 matching D3dDevice::vsConstants[21..24]
  float uv_scale[4];   // xy = UV0 scale from vsConstants[200].xy
};
static_assert(sizeof(Blit2DVsUniforms) == 80);

struct Blit2DPsUniforms {
  uint32_t swizzle0[4];   // 0=R,1=G,2=B,3=A,4=0.0,5=1.0 for tex0
  uint32_t swizzle1[4];   // 0=R,1=G,2=B,3=A,4=0.0,5=1.0 for tex1
  float alpha_test[4];    // [0]=enable (>0.5), [1]=Xenos CompareFunction (0..7), [2]=ref, [3]=0
  uint32_t mode_flags[4]; // [0]=is_8bit_font, [1]=is_screen_copy, [2]=0, [3]=0
};
static_assert(sizeof(Blit2DPsUniforms) == 64);

inline ShaderBytecode GetTier1VertexShaderDxbc() noexcept {
#ifdef _WIN32
  return {dxbc::kBlit2dVsDxbc, sizeof(dxbc::kBlit2dVsDxbc), 0u, 1u};
#else
  return {nullptr, 0u, 0u, 0u};
#endif
}

inline ShaderBytecode GetTier1PixelShaderDxbc(NativeShaderKind kind) noexcept {
#ifdef _WIN32
  switch (kind) {
    case NativeShaderKind::kBlitUntextured:
      return {dxbc::kBlitUntexturedPsDxbc, sizeof(dxbc::kBlitUntexturedPsDxbc), 0u, 1u};
    case NativeShaderKind::kBlitTextured:
    case NativeShaderKind::kBlit8Bit:
    case NativeShaderKind::kBlit8BitScreen:
      return {dxbc::kBlitTexturedPsDxbc, sizeof(dxbc::kBlitTexturedPsDxbc), 2u, 1u};
    case NativeShaderKind::kBlitPaletted:
      return {dxbc::kBlitPalettedPsDxbc, sizeof(dxbc::kBlitPalettedPsDxbc), 2u, 1u};
    case NativeShaderKind::kYuvVideo:
      return {dxbc::kYuvVideoPsDxbc, sizeof(dxbc::kYuvVideoPsDxbc), 3u, 0u};
    case NativeShaderKind::kUnknown:
    default:
      return {nullptr, 0u, 0u, 0u};
  }
#else
  (void)kind;
  return {nullptr, 0u, 0u, 0u};
#endif
}

}  // namespace doa4::native_render
