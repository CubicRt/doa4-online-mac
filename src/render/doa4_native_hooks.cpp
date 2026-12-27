// Guest D3D9 ring/fence/tiling-replay hooks for the doa4_native graphics driver.
//
// When ActiveNativeDriver() == nullptr (default Xenos path), every hook takes a
// single-branch fast-path passthrough to __imp__sub_* with zero behavioral change.

#include <cstdint>

#include <rex/memory.h>
#include <rex/ppc/context.h>
#include <rex/ppc/hook.h>

#include "render/doa4_native_driver.h"
#include "render/doa4_native_sync.h"
#include "rollback/rb_announce.h"

extern "C" {
REX_EXTERN(__imp__sub_82759CE8);
REX_EXTERN(__imp__sub_82759980);
REX_EXTERN(__imp__sub_8275BFB0);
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
