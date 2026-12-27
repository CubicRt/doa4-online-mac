// Guest D3D9 ring/fence/tiling-replay hooks for the doa4_native graphics driver.
//
// When ActiveNativeDriver() == nullptr (default Xenos path), every hook takes a
// single-branch fast-path passthrough to __imp__sub_* with zero behavioral change.

#include <cstdint>

#include <rex/memory.h>
#include <rex/ppc/context.h>
#include <rex/ppc/hook.h>

#include "render/doa4_native_capture.h"
#include "render/doa4_native_driver.h"
#include "render/doa4_native_sync.h"
#include "rollback/rb_announce.h"

extern "C" {
REX_EXTERN(__imp__sub_82759CE8);
REX_EXTERN(__imp__sub_82759980);
REX_EXTERN(__imp__sub_8275BFB0);
REX_EXTERN(__imp__sub_8274F0C0);
REX_EXTERN(__imp__sub_82758A48);
REX_EXTERN(__imp__sub_82750AC8);
REX_EXTERN(__imp__sub_8274FDD8);
REX_EXTERN(__imp__sub_8274C840);
#if !defined(DOA4_ROLLBACK)
REX_EXTERN(__imp__sub_824F0F78);
#endif
}

// gfx_EmitSegmentPointerMemWrites: preserve ring/fence counter bookkeeping in
// __imp__sub_82759CE8, then publish completedFence and completedSegmentPos
// directly so guest fence waits complete without a Xenos command processor.
REX_HOOK_RAW(sub_82759CE8) {
  if (doa4::native_render::ActiveNativeDriver() == nullptr) {
    __imp__sub_82759CE8(ctx, base);
    return;
  }
  const uint32_t dev = ctx.r3.u32;
  if (dev == 0) {
    __imp__sub_82759CE8(ctx, base);
    return;
  }
  const uint32_t fence_block = rex::memory::load_and_swap<uint32_t>(
      base + dev + doa4::native_render::kDevFenceBlockOffset);
  const uint32_t cur_fence = rex::memory::load_and_swap<uint32_t>(
      base + dev + doa4::native_render::kDevCurrentFenceOffset);
  const uint32_t ring_wrap = rex::memory::load_and_swap<uint32_t>(
      base + dev + doa4::native_render::kDevRingWrapCountOffset);
  const uint32_t cmd_ptr = rex::memory::load_and_swap<uint32_t>(
      base + dev + doa4::native_render::kDevCmdPtrOffset);

  __imp__sub_82759CE8(ctx, base);

  if (fence_block != 0) {
    DOA4_RB_ANNOUNCE(base + fence_block + doa4::native_render::kFenceCompletedFenceOffset, 8u);
    rex::memory::store_and_swap<uint32_t>(
        base + fence_block + doa4::native_render::kFenceCompletedFenceOffset, cur_fence);
    rex::memory::store_and_swap<uint32_t>(
        base + fence_block + doa4::native_render::kFenceCompletedSegmentPosOffset,
        doa4::native_render::ComputeCompletedSegmentPos(ring_wrap, cmd_ptr));
  }
}

// gfx_EmitIndirectBufferPacket: skip primary ring writes, CP_RB_WPTR MMIO pokes,
// and PM4 submission when doa4_native is active.
REX_HOOK_RAW(sub_82759980) {
  if (doa4::native_render::ActiveNativeDriver() == nullptr) {
    __imp__sub_82759980(ctx, base);
    return;
  }
}

// gfx_EndTilingReplay: temporarily set commandFlags bit 2 to skip only
// gfx_AppendCommandSegmentLocked so replay.pendingBlocks never increments,
// while running all recordRetainPos/segmentList/drawPatchList cleanup verbatim.
REX_HOOK_RAW(sub_8275BFB0) {
  if (doa4::native_render::ActiveNativeDriver() == nullptr) {
    __imp__sub_8275BFB0(ctx, base);
    return;
  }
  const uint32_t dev = ctx.r3.u32;
  if (dev == 0) {
    __imp__sub_8275BFB0(ctx, base);
    return;
  }
  uint8_t* const flags_ptr = base + dev + doa4::native_render::kDevCommandFlagsOffset;
  const uint8_t saved = *flags_ptr;
  DOA4_RB_ANNOUNCE(flags_ptr, 1u);
  *flags_ptr = static_cast<uint8_t>(saved | doa4::native_render::kDevCommandFlagSkipReplayBit);

  __imp__sub_8275BFB0(ctx, base);

  // Restore only bit 2 without clobbering other flag bits changed inside __imp__sub_8275BFB0.
  DOA4_RB_ANNOUNCE(flags_ptr, 1u);
  *flags_ptr = static_cast<uint8_t>(
      (*flags_ptr & ~doa4::native_render::kDevCommandFlagSkipReplayBit) |
      (saved & doa4::native_render::kDevCommandFlagSkipReplayBit));
}

// D3DDevice_ClearF(dev=r3, flags=r4, pRect=r5, pColor=r6, Z=f1, Stencil=r8).
REX_HOOK_RAW(sub_8274F0C0) {
  if (doa4::native_render::ActiveNativeDriver() == nullptr) {
    __imp__sub_8274F0C0(ctx, base);
    return;
  }
  doa4::native_render::CaptureClearF(base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
                                     static_cast<float>(ctx.f1.f64), ctx.r8.u32);
  __imp__sub_8274F0C0(ctx, base);
}

// D3DDevice_SetRenderTargetSlot(dev=r3, slot=r4, pRenderTarget=r5).
REX_HOOK_RAW(sub_82758A48) {
  if (doa4::native_render::ActiveNativeDriver() == nullptr) {
    __imp__sub_82758A48(ctx, base);
    return;
  }
  doa4::native_render::CaptureSetRenderTargetSlot(base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32);
  __imp__sub_82758A48(ctx, base);
}

// D3DDevice_BeginVertices(dev=r3, primType=r4, vertexCount=r5, stride=r6) -> vertexPtr in r3.
REX_HOOK_RAW(sub_82750AC8) {
  if (doa4::native_render::ActiveNativeDriver() == nullptr) {
    __imp__sub_82750AC8(ctx, base);
    return;
  }
  const uint32_t dev = ctx.r3.u32;
  const uint32_t prim_type = ctx.r4.u32;
  const uint32_t vertex_count = ctx.r5.u32;
  const uint32_t stride = ctx.r6.u32;
  doa4::native_render::CaptureBeginVerticesBefore(base, dev);
  __imp__sub_82750AC8(ctx, base);
  doa4::native_render::CaptureBeginVerticesAfter(base, dev, prim_type, vertex_count, stride,
                                                 ctx.r3.u32);
}

// D3DDevice_Resolve(dev=r3, flags=r4, pSourceRect=r5, pDestTexture=r6, pDestPoint=r7, ...).
REX_HOOK_RAW(sub_8274FDD8) {
  if (doa4::native_render::ActiveNativeDriver() == nullptr) {
    __imp__sub_8274FDD8(ctx, base);
    return;
  }
  doa4::native_render::CaptureResolve(base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
                                      ctx.r7.u32);
  __imp__sub_8274FDD8(ctx, base);
}

// D3DBaseTexture_Unlock(pTexture=r3, ...).
REX_HOOK_RAW(sub_8274C840) {
  if (doa4::native_render::ActiveNativeDriver() == nullptr) {
    __imp__sub_8274C840(ctx, base);
    return;
  }
  doa4::native_render::CaptureTextureUnlock(base, ctx.r3.u32);
  __imp__sub_8274C840(ctx, base);
}

#if !defined(DOA4_ROLLBACK)
// gfx_BeginFrameTargets fallback when DOA4_ROLLBACK is disabled (rollback builds chain inside
// src/rollback/rb_render_skip_hooks.cpp).
REX_HOOK_RAW(sub_824F0F78) {
  if (doa4::native_render::ActiveNativeDriver() == nullptr) {
    __imp__sub_824F0F78(ctx, base);
    return;
  }
  doa4::native_render::CaptureBeginFrame(base);
  __imp__sub_824F0F78(ctx, base);
}
#endif
