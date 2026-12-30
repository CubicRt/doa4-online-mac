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

struct ClearRectVsUniforms {
  float rect_ndc[4];   // {left_x, top_y, right_x, bottom_y} in D3D12 NDC
  float depth_val[4];  // [0]=clear depth Z (0.0f for depth-resolve)
};
static_assert(sizeof(ClearRectVsUniforms) == 32);

struct ClearRectPsUniforms {
  float clear_color[4];
};
static_assert(sizeof(ClearRectPsUniforms) == 16);

struct FxaaPresentPsUniforms {
  float inv_size_and_mode[4];
};
static_assert(sizeof(FxaaPresentPsUniforms) == 16);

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

inline ShaderBytecode GetTier1DummyDepthPixelShaderDxbc() noexcept {
#ifdef _WIN32
  return {dxbc::kDummyDepthPsDxbc, sizeof(dxbc::kDummyDepthPsDxbc), 0u, 0u};
#else
  return {nullptr, 0u, 0u, 0u};
#endif
}

inline ShaderBytecode GetTier1DepthResolvePixelShaderDxbc() noexcept {
#ifdef _WIN32
  return {dxbc::kDepthResolvePsDxbc, sizeof(dxbc::kDepthResolvePsDxbc), 1u, 0u};
#else
  return {nullptr, 0u, 0u, 0u};
#endif
}

inline ShaderBytecode GetTier1ClearRectVertexShaderDxbc() noexcept {
#ifdef _WIN32
  return {dxbc::kClearRectVsDxbc, sizeof(dxbc::kClearRectVsDxbc), 0u, 1u};
#else
  return {nullptr, 0u, 0u, 0u};
#endif
}

inline ShaderBytecode GetTier1ClearRectPixelShaderDxbc() noexcept {
#ifdef _WIN32
  return {dxbc::kClearRectPsDxbc, sizeof(dxbc::kClearRectPsDxbc), 0u, 1u};
#else
  return {nullptr, 0u, 0u, 0u};
#endif
}

inline ShaderBytecode GetTier1FxaaPresentPixelShaderDxbc() noexcept {
#ifdef _WIN32
  return {dxbc::kFxaaPresentPsDxbc, sizeof(dxbc::kFxaaPresentPsDxbc), 2u, 1u};
#else
  return {nullptr, 0u, 0u, 0u};
#endif
}

inline ShaderBytecode GetTier1Blur12PsDxbc() noexcept {
#ifdef _WIN32
  return {dxbc::kTier1Blur12PsDxbc, sizeof(dxbc::kTier1Blur12PsDxbc), 1u, 2u};
#else
  return {nullptr, 0u, 1u, 2u};
#endif
}

inline ShaderBytecode GetTier1Blur4PsDxbc() noexcept {
#ifdef _WIN32
  return {dxbc::kTier1Blur4PsDxbc, sizeof(dxbc::kTier1Blur4PsDxbc), 1u, 2u};
#else
  return {nullptr, 0u, 1u, 2u};
#endif
}

inline ShaderBytecode GetTier1DofCompositePsDxbc() noexcept {
#ifdef _WIN32
  return {dxbc::kTier1DofCompositePsDxbc, sizeof(dxbc::kTier1DofCompositePsDxbc), 3u, 2u};
#else
  return {nullptr, 0u, 3u, 2u};
#endif
}

inline ShaderBytecode GetTier1CopyRgbaPsDxbc() noexcept {
#ifdef _WIN32
  return {dxbc::kTier1CopyRgbaPsDxbc, sizeof(dxbc::kTier1CopyRgbaPsDxbc), 1u, 2u};
#else
  return {nullptr, 0u, 1u, 2u};
#endif
}

inline ShaderBytecode GetTier1BrightpassPsDxbc() noexcept {
#ifdef _WIN32
  return {dxbc::kTier1BrightpassPsDxbc, sizeof(dxbc::kTier1BrightpassPsDxbc), 1u, 2u};
#else
  return {nullptr, 0u, 1u, 2u};
#endif
}

}  // namespace doa4::native_render
