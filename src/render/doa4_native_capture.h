// Guest 2D/UI/video/clear/RT/resolve/unlock command capture for doa4_native.
#pragma once

#include <cstdint>

namespace doa4::native_render {

void CaptureBeginFrame(uint8_t* base);
void CaptureClearF(uint8_t* base,
                   uint32_t dev,
                   uint32_t flags,
                   uint32_t rect_addr,
                   uint32_t color_addr,
                   float clear_z,
                   uint32_t clear_stencil);
void CaptureSetRenderTargetSlot(uint8_t* base, uint32_t dev, uint32_t slot, uint32_t target_addr);
void CaptureBeginVerticesBefore(uint8_t* base, uint32_t dev);
void CaptureBeginVerticesAfter(uint8_t* base,
                               uint32_t dev,
                               uint32_t prim_type,
                               uint32_t vertex_count,
                               uint32_t stride,
                               uint32_t vertex_ptr);
void CaptureResolve(uint8_t* base,
                    uint32_t dev,
                    uint32_t flags,
                    uint32_t src_rect_addr,
                    uint32_t dest_tex_addr,
                    uint32_t dest_point_addr);
void CaptureTextureUnlock(uint8_t* base, uint32_t tex_addr);
void CaptureSubmitSwap(uint8_t* base, bool gpu_discard_active);
void CaptureReset();
uint64_t CaptureGetTexFailedCount() noexcept;

}  // namespace doa4::native_render
