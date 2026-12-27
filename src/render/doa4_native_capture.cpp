#include "render/doa4_native_capture.h"

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <span>
#include <unordered_set>
#include <utility>
#include <vector>

#include <rex/guest.h>
#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/memory.h>
#include <rex/savestate.h>

#include "render/doa4_native_2d.h"
#include "render/doa4_native_driver.h"
#include "render/doa4_native_texture.h"

namespace doa4::native_render {
namespace {

constexpr uint32_t kDefaultRtWidth = 1280u;
constexpr uint32_t kDefaultRtHeight = 720u;
constexpr uint32_t kPhysicalMemWindowBytes = 0x20000000u;
constexpr uint32_t kTexBaseFlushCleanValue = 0xFFFF0000u;
constexpr uint32_t kClearFlagColor = 0x01u;
constexpr uint32_t kResolveTargetTypeMask = 0x07u;
constexpr uint32_t kVsConstMvpStart = 21u;
constexpr uint32_t kVsConstUvScale = 200u;
constexpr uint32_t kVsConstStrideBytes = 16u;
constexpr uint32_t kTextureFetchStrideBytes = 24u;
constexpr uint32_t kMaxCaptureTexFailLogs = 5u;

std::atomic<uint64_t> g_capture_tex_failed{0u};
std::atomic<uint32_t> g_capture_tex_fail_logged{0u};

void RecordCaptureTexFailure(const char* reason, uint32_t tex_addr, const uint32_t fetch[6]) {
  g_capture_tex_failed.fetch_add(1u, std::memory_order_relaxed);
  const uint32_t prev = g_capture_tex_fail_logged.fetch_add(1u, std::memory_order_relaxed);
  if (prev < kMaxCaptureTexFailLogs) {
    REXLOG_WARN(
        "[doa4][NATIVE] texture capture failed ({}): tex_addr=0x{:08X} "
        "fetch=[0x{:08X}, 0x{:08X}, 0x{:08X}, 0x{:08X}, 0x{:08X}, 0x{:08X}]",
        reason, tex_addr, fetch[0], fetch[1], fetch[2], fetch[3], fetch[4], fetch[5]);
  }
}

struct PendingImmediateDraw {
  bool active = false;
  uint32_t prim_type = 0u;
  uint32_t vertex_count = 0u;
  uint32_t stride = 0u;
  uint32_t vertex_ptr = 0u;
  Draw2DCmd cmd{};
};

struct CaptureState {
  std::mutex mutex;
  NativeFrameCommands current_frame{};
  std::vector<TextureUploadCmd> pending_uploads{};
  PendingImmediateDraw pending_draw{};
  std::unordered_set<uint64_t> uploaded_tex_keys{};
  std::unordered_set<uint32_t> dirty_tex_addrs{};
  std::unordered_set<uint32_t> rt_alias_addrs{};
  uint32_t current_rt_w = kDefaultRtWidth;
  uint32_t current_rt_h = kDefaultRtHeight;
};

CaptureState& GetState() {
  static CaptureState state;
  return state;
}

inline uint32_t LoadBeU32(const uint8_t* ptr) noexcept {
  return rex::memory::load_and_swap<uint32_t>(ptr);
}

inline int32_t LoadBeI32(const uint8_t* ptr) noexcept {
  return static_cast<int32_t>(LoadBeU32(ptr));
}

inline float LoadBeF32(const uint8_t* ptr) noexcept {
  return std::bit_cast<float>(LoadBeU32(ptr));
}

inline const uint8_t* GuestConstPtr(uint8_t* base, uint32_t guest_addr) noexcept {
  if (base == nullptr || guest_addr == 0u) {
    return nullptr;
  }
  return rex::memory::GuestPtr(base, guest_addr);
}

Known2DShaders ReadKnown2DShaders(uint8_t* base) noexcept {
  Known2DShaders known{};
  known.yuv_vs = LoadBeU32(rex::memory::GuestPtr(base, kGlobalYuvHandles + 0u));
  known.yuv_ps1 = LoadBeU32(rex::memory::GuestPtr(base, kGlobalYuvHandles + 8u));
  known.yuv_ps2 = LoadBeU32(rex::memory::GuestPtr(base, kGlobalYuvHandles + 12u));
  known.blit_vs_uv0 = LoadBeU32(rex::memory::GuestPtr(base, kGlobalBlitVsUv0));
  known.blit_vs_uv1 = LoadBeU32(rex::memory::GuestPtr(base, kGlobalBlitVsUv1));
  known.blit_vs_uv2 = LoadBeU32(rex::memory::GuestPtr(base, kGlobalBlitVsUv2));
  known.blit_ps_untextured = LoadBeU32(rex::memory::GuestPtr(base, kGlobalBlitPsUntextured));
  known.blit_ps_textured = LoadBeU32(rex::memory::GuestPtr(base, kGlobalBlitPsTextured));
  known.blit_ps_8bit = LoadBeU32(rex::memory::GuestPtr(base, kGlobalBlitPs8Bit));
  known.blit_ps_8bit_preset2 = LoadBeU32(rex::memory::GuestPtr(base, kGlobalBlitPs8BitPreset2));
  known.blit_ps_8bit_screen = LoadBeU32(rex::memory::GuestPtr(base, kGlobalBlitPs8BitScreen));
  known.blit_ps_paletted = LoadBeU32(rex::memory::GuestPtr(base, kGlobalBlitPsPaletted));
  return known;
}

void ReadGuestTexDims(uint8_t* base, uint32_t tex_addr, uint32_t& w, uint32_t& h) noexcept {
  const uint32_t fetch_size =
      LoadBeU32(rex::memory::GuestPtr(base, tex_addr + kTexFetchSizeOffset));
  w = (fetch_size & 0x1FFFu) + 1u;
  h = ((fetch_size >> 13u) & 0x1FFFu) + 1u;
}

void UpsertPendingUpload(std::vector<TextureUploadCmd>& pending, TextureUploadCmd&& upload) {
  for (TextureUploadCmd& existing : pending) {
    if (existing.key == upload.key) {
      existing = std::move(upload);
      return;
    }
  }
  pending.push_back(std::move(upload));
}

uint32_t SamplerCountForShader(NativeShaderKind kind) noexcept {
  switch (kind) {
    case NativeShaderKind::kBlitUntextured:
      return 0u;
    case NativeShaderKind::kBlitTextured:
    case NativeShaderKind::kBlit8Bit:
      return 1u;
    case NativeShaderKind::kBlit8BitScreen:
    case NativeShaderKind::kBlitPaletted:
      return 2u;
    case NativeShaderKind::kYuvVideo:
      return 3u;
    case NativeShaderKind::kUnknown:
    default:
      return 0u;
  }
}

void FlushPendingImmediateDrawLocked(CaptureState& state, uint8_t* base) {
  if (!state.pending_draw.active) {
    return;
  }
  state.pending_draw.active = false;
  if (base == nullptr || rex::savestate::IsGpuDiscardActive() ||
      state.pending_draw.vertex_ptr == 0u || state.pending_draw.vertex_count == 0u ||
      state.pending_draw.stride == 0u) {
    return;
  }
  const uint32_t remaining_u32 = std::numeric_limits<uint32_t>::max() - state.pending_draw.vertex_ptr;
  if (state.pending_draw.vertex_count > remaining_u32 / state.pending_draw.stride) {
    return;
  }
  const size_t byte_len =
      static_cast<size_t>(state.pending_draw.vertex_count) * static_cast<size_t>(state.pending_draw.stride);
  const uint8_t* vtx_src = GuestConstPtr(base, state.pending_draw.vertex_ptr);
  if (vtx_src == nullptr) {
    return;
  }
  const uint32_t first_vtx = static_cast<uint32_t>(state.current_frame.vertices.size());
  const size_t emitted = UnpackImmediateVertices(
      state.pending_draw.prim_type, state.pending_draw.vertex_count, state.pending_draw.stride,
      vtx_src, byte_len, state.pending_draw.cmd.shader_kind == NativeShaderKind::kYuvVideo,
      state.current_frame.vertices);
  if (emitted == 0u) {
    return;
  }
  state.pending_draw.cmd.first_vertex = first_vtx;
  state.pending_draw.cmd.vertex_count = static_cast<uint32_t>(emitted);
  const uint32_t draw_idx = static_cast<uint32_t>(state.current_frame.draws.size());
  state.current_frame.draws.push_back(state.pending_draw.cmd);
  state.current_frame.order.push_back(NativeCmdEntry{NativeCmdType::kDraw2D, draw_idx});
}

}  // namespace

void CaptureBeginFrame(uint8_t* base) {
  (void)base;
  CaptureState& state = GetState();
  std::lock_guard<std::mutex> lock(state.mutex);
  state.pending_draw.active = false;
  state.current_frame.Clear();
  state.current_rt_w = kDefaultRtWidth;
  state.current_rt_h = kDefaultRtHeight;
}

void CaptureClearF(uint8_t* base,
                   uint32_t dev,
                   uint32_t flags,
                   uint32_t rect_addr,
                   uint32_t color_addr,
                   float clear_z,
                   uint32_t clear_stencil) {
  (void)dev;
  CaptureState& state = GetState();
  std::lock_guard<std::mutex> lock(state.mutex);
  FlushPendingImmediateDrawLocked(state, base);
  if (base == nullptr || rex::savestate::IsGpuDiscardActive() || (flags & kClearFlagColor) == 0u) {
    return;
  }
  ClearCmd clr{};
  clr.flags = flags;
  clr.depth = clear_z;
  clr.stencil = clear_stencil;
  if (color_addr != 0u) {
    const uint8_t* color_ptr = rex::memory::GuestPtr(base, color_addr);
    for (uint32_t i = 0u; i < 4u; ++i) {
      clr.color[i] = LoadBeF32(color_ptr + i * 4u);
    }
  } else {
    clr.color[0] = 0.0f;
    clr.color[1] = 0.0f;
    clr.color[2] = 0.0f;
    clr.color[3] = 0.0f;
  }
  if (rect_addr != 0u) {
    const uint8_t* rect_ptr = rex::memory::GuestPtr(base, rect_addr);
    clr.has_rect = true;
    for (uint32_t i = 0u; i < 4u; ++i) {
      clr.rect[i] = LoadBeI32(rect_ptr + i * 4u);
    }
  }
  const uint32_t clear_idx = static_cast<uint32_t>(state.current_frame.clears.size());
  state.current_frame.clears.push_back(clr);
  state.current_frame.order.push_back(NativeCmdEntry{NativeCmdType::kClear, clear_idx});
}

void CaptureSetRenderTargetSlot(uint8_t* base, uint32_t dev, uint32_t slot, uint32_t target_addr) {
  (void)dev;
  CaptureState& state = GetState();
  std::lock_guard<std::mutex> lock(state.mutex);
  FlushPendingImmediateDrawLocked(state, base);
  if (base == nullptr || rex::savestate::IsGpuDiscardActive() || slot != 0u) {
    return;
  }
  const uint32_t default_targets =
      LoadBeU32(rex::memory::GuestPtr(base, kGlobalDefaultTargetsPtr));
  const uint32_t main_color_surf =
      default_targets != 0u
          ? LoadBeU32(rex::memory::GuestPtr(base, default_targets + kFrameTargetColorSurfaceOffset))
          : 0u;
  const bool is_main =
      (target_addr == 0u) || (main_color_surf != 0u && target_addr == main_color_surf);
  uint32_t w = kDefaultRtWidth;
  uint32_t h = kDefaultRtHeight;
  if (!is_main) {
    ReadGuestTexDims(base, target_addr, w, h);
  }
  state.current_rt_w = w;
  state.current_rt_h = h;
  const uint32_t rt_idx = static_cast<uint32_t>(state.current_frame.set_rts.size());
  state.current_frame.set_rts.push_back(SetRenderTargetCmd{target_addr, w, h, is_main});
  state.current_frame.order.push_back(NativeCmdEntry{NativeCmdType::kSetRt, rt_idx});
}

void CaptureBeginVerticesBefore(uint8_t* base, uint32_t dev) {
  (void)dev;
  CaptureState& state = GetState();
  std::lock_guard<std::mutex> lock(state.mutex);
  FlushPendingImmediateDrawLocked(state, base);
}

void CaptureBeginVerticesAfter(uint8_t* base,
                               uint32_t dev,
                               uint32_t prim_type,
                               uint32_t vertex_count,
                               uint32_t stride,
                               uint32_t vertex_ptr) {
  CaptureState& state = GetState();
  std::lock_guard<std::mutex> lock(state.mutex);
  if (base == nullptr || rex::savestate::IsGpuDiscardActive() || dev == 0u || vertex_ptr == 0u ||
      vertex_count == 0u || stride == 0u) {
    return;
  }

  const uint32_t ps_handle = LoadBeU32(rex::memory::GuestPtr(base, dev + kDevPixelShaderOffset));
  const NativeShaderKind kind = Classify2DShader(ps_handle, ReadKnown2DShaders(base));
  if (kind == NativeShaderKind::kUnknown) {
    return;
  }

  Draw2DCmd cmd{};
  cmd.shader_kind = kind;

  const uint32_t blend_flags =
      LoadBeU32(rex::memory::GuestPtr(base, dev + kDevBlendAndPresentFlagsOffset));
  const uint32_t rb_blend0 =
      LoadBeU32(rex::memory::GuestPtr(base, dev + kDevRbBlendControl0Offset));
  const uint32_t rb_cmask = LoadBeU32(rex::memory::GuestPtr(base, dev + kDevRbColorMaskOffset));
  cmd.blend_key = DecodeBlendState(blend_flags, rb_blend0, rb_cmask);

  for (uint32_t i = 0u; i < 4u; ++i) {
    cmd.blend_factor[i] =
        LoadBeF32(rex::memory::GuestPtr(base, dev + kDevRbBlendRedOffset + i * 4u));
  }

  const uint32_t rb_colorctrl =
      LoadBeU32(rex::memory::GuestPtr(base, dev + kDevRbColorControlOffset));
  const float alpha_ref = LoadBeF32(rex::memory::GuestPtr(base, dev + kDevRbAlphaRefOffset));
  cmd.alpha_test[0] = (rb_colorctrl & 8u) != 0u ? 1.0f : 0.0f;
  cmd.alpha_test[1] = static_cast<float>(rb_colorctrl & 7u);
  cmd.alpha_test[2] = alpha_ref;
  cmd.alpha_test[3] = 0.0f;

  if (kind == NativeShaderKind::kBlit8Bit) {
    cmd.mode_flags[0] = 1u;
    cmd.mode_flags[1] = 0u;
  } else if (kind == NativeShaderKind::kBlit8BitScreen) {
    cmd.mode_flags[0] = 1u;
    cmd.mode_flags[1] = 1u;
  }

  if (kind == NativeShaderKind::kYuvVideo) {
    cmd.mvp_rows[0] = 1.0f;
    cmd.mvp_rows[5] = 1.0f;
    cmd.mvp_rows[10] = 1.0f;
    cmd.mvp_rows[15] = 1.0f;
    cmd.uv_scale[0] = 1.0f;
    cmd.uv_scale[1] = 1.0f;
  } else {
    const uint32_t mvp_base = dev + kDevVsConstantsOffset + kVsConstMvpStart * kVsConstStrideBytes;
    const uint8_t* mvp_ptr = rex::memory::GuestPtr(base, mvp_base);
    for (uint32_t i = 0u; i < 16u; ++i) {
      cmd.mvp_rows[i] = LoadBeF32(mvp_ptr + i * 4u);
    }
    const uint32_t uv_base = dev + kDevVsConstantsOffset + kVsConstUvScale * kVsConstStrideBytes;
    const uint8_t* uv_ptr = rex::memory::GuestPtr(base, uv_base);
    for (uint32_t i = 0u; i < 4u; ++i) {
      cmd.uv_scale[i] = LoadBeF32(uv_ptr + i * 4u);
    }
    if (cmd.uv_scale[0] == 0.0f && cmd.uv_scale[1] == 0.0f) {
      cmd.uv_scale[0] = 1.0f;
      cmd.uv_scale[1] = 1.0f;
      cmd.uv_scale[2] = 0.0f;
      cmd.uv_scale[3] = 0.0f;
    }
  }

  const uint8_t* vp_ptr = rex::memory::GuestPtr(base, dev + kDevViewportOffset);
  cmd.viewport[0] = static_cast<float>(LoadBeU32(vp_ptr + 0u));
  cmd.viewport[1] = static_cast<float>(LoadBeU32(vp_ptr + 4u));
  cmd.viewport[2] = static_cast<float>(LoadBeU32(vp_ptr + 8u));
  cmd.viewport[3] = static_cast<float>(LoadBeU32(vp_ptr + 12u));
  cmd.viewport[4] = LoadBeF32(vp_ptr + 16u);
  cmd.viewport[5] = LoadBeF32(vp_ptr + 20u);

  cmd.scissor_enabled =
      LoadBeU32(rex::memory::GuestPtr(base, dev + kDevScissorTestEnableOffset)) != 0u;
  const uint8_t* scissor_ptr = rex::memory::GuestPtr(base, dev + kDevScissorRectOffset);
  for (uint32_t i = 0u; i < 4u; ++i) {
    cmd.scissor[i] = LoadBeI32(scissor_ptr + i * 4u);
  }

  cmd.guest_rt_w = state.current_rt_w;
  cmd.guest_rt_h = state.current_rt_h;

  const uint32_t sampler_count = SamplerCountForShader(kind);
  for (uint32_t s = 0u; s < sampler_count; ++s) {
    const uint32_t tex_addr =
        LoadBeU32(rex::memory::GuestPtr(base, dev + kDevTexturesOffset + s * 4u));
    const uint8_t* fetch_ptr =
        rex::memory::GuestPtr(base, dev + kDevTextureFetchOffset + s * kTextureFetchStrideBytes);
    uint32_t fetch[6] = {};
    for (uint32_t d = 0u; d < 6u; ++d) {
      fetch[d] = LoadBeU32(fetch_ptr + d * 4u);
    }
    cmd.samplers[s] = DecodeSamplerKey(fetch[0], fetch[3]);
    if (tex_addr != 0u && state.rt_alias_addrs.contains(tex_addr)) {
      // Host RT aliases are already linear RGBA8_UNORM; keep identity swizzle to avoid double R/B swap.
      cmd.tex_rt_aliases[s] = tex_addr;
      cmd.tex_keys[s] = 0u;
      cmd.swizzles[s][0] = 0u;
      cmd.swizzles[s][1] = 1u;
      cmd.swizzles[s][2] = 2u;
      cmd.swizzles[s][3] = 3u;
    } else if (tex_addr != 0u) {
      for (uint32_t c = 0u; c < 4u; ++c) {
        cmd.swizzles[s][c] = DecodeSwizzleChannel(fetch[3], c);
      }
      DecodedTextureInfo info{};
      if (DescribeGuestTexture(fetch, &info)) {
        const uint32_t base_flush =
            LoadBeU32(rex::memory::GuestPtr(base, tex_addr + kTexBaseFlushOffset));
        const bool dirty =
            state.dirty_tex_addrs.contains(tex_addr) || (base_flush != kTexBaseFlushCleanValue);
        if (dirty || !state.uploaded_tex_keys.contains(info.key)) {
          Doa4NativeGraphicsDriver* drv = ActiveNativeDriver();
          rex::IPhysicalMemory* phys = drv != nullptr ? drv->PhysicalMemory() : nullptr;
          if (phys != nullptr) {
            const auto span_res = phys->GetReadOnlyPhysicalSpan({0u, kPhysicalMemWindowBytes});
            if (span_res) {
              const std::span<const std::byte> span = *span_res;
              TextureUploadCmd upload{};
              if (DecodeGuestTextureMip0(fetch, reinterpret_cast<const uint8_t*>(span.data()),
                                         span.size(), &upload, nullptr)) {
                UpsertPendingUpload(state.pending_uploads, std::move(upload));
                state.uploaded_tex_keys.insert(info.key);
              } else {
                RecordCaptureTexFailure("decode", tex_addr, fetch);
              }
              state.dirty_tex_addrs.erase(tex_addr);
            }
          }
        }
        cmd.tex_keys[s] = info.key;
      } else {
        RecordCaptureTexFailure("describe", tex_addr, fetch);
      }
    }
  }

  state.pending_draw.active = true;
  state.pending_draw.prim_type = prim_type;
  state.pending_draw.vertex_count = vertex_count;
  state.pending_draw.stride = stride;
  state.pending_draw.vertex_ptr = vertex_ptr;
  state.pending_draw.cmd = cmd;
}

void CaptureResolve(uint8_t* base,
                    uint32_t dev,
                    uint32_t flags,
                    uint32_t src_rect_addr,
                    uint32_t dest_tex_addr,
                    uint32_t dest_point_addr) {
  (void)dev;
  CaptureState& state = GetState();
  std::lock_guard<std::mutex> lock(state.mutex);
  FlushPendingImmediateDrawLocked(state, base);
  if (base == nullptr || rex::savestate::IsGpuDiscardActive() ||
      (flags & kResolveTargetTypeMask) != 0u || dest_tex_addr == 0u) {
    return;
  }
  ResolveCmd res{};
  res.dest_tex_addr = dest_tex_addr;
  res.src_rt_w = state.current_rt_w;
  res.src_rt_h = state.current_rt_h;
  ReadGuestTexDims(base, dest_tex_addr, res.dest_w, res.dest_h);
  if (src_rect_addr != 0u) {
    const uint8_t* rect_ptr = rex::memory::GuestPtr(base, src_rect_addr);
    res.has_src_rect = true;
    for (uint32_t i = 0u; i < 4u; ++i) {
      res.src_rect[i] = LoadBeI32(rect_ptr + i * 4u);
    }
  }
  if (dest_point_addr != 0u) {
    const uint8_t* pt_ptr = rex::memory::GuestPtr(base, dest_point_addr);
    res.has_dest_point = true;
    res.dest_point[0] = LoadBeI32(pt_ptr + 0u);
    res.dest_point[1] = LoadBeI32(pt_ptr + 4u);
  }
  state.rt_alias_addrs.insert(dest_tex_addr);
  state.dirty_tex_addrs.erase(dest_tex_addr);
  const uint32_t res_idx = static_cast<uint32_t>(state.current_frame.resolves.size());
  state.current_frame.resolves.push_back(res);
  state.current_frame.order.push_back(NativeCmdEntry{NativeCmdType::kResolve, res_idx});
}

void CaptureTextureUnlock(uint8_t* base, uint32_t tex_addr) {
  CaptureState& state = GetState();
  std::lock_guard<std::mutex> lock(state.mutex);
  FlushPendingImmediateDrawLocked(state, base);
  if (tex_addr != 0u) {
    state.dirty_tex_addrs.insert(tex_addr);
    state.rt_alias_addrs.erase(tex_addr);
  }
}

void CaptureSubmitSwap(uint8_t* base, bool gpu_discard_active) {
  NativeFrameCommands frame;
  std::vector<TextureUploadCmd> uploads;
  {
    CaptureState& state = GetState();
    std::lock_guard<std::mutex> lock(state.mutex);
    FlushPendingImmediateDrawLocked(state, base);
    frame = std::move(state.current_frame);
    state.current_frame.Clear();
    // Preserve pending uploads across discard swaps so uploaded_tex_keys stays consistent with GPU state.
    if (!gpu_discard_active) {
      uploads = std::move(state.pending_uploads);
      state.pending_uploads.clear();
    }
  }
  if (Doa4NativeGraphicsDriver* drv = ActiveNativeDriver()) {
    const bool accepted =
        drv->SubmitNativeFrame(std::move(frame), std::move(uploads), gpu_discard_active);
    if (!accepted && !uploads.empty()) {
      CaptureState& state = GetState();
      std::lock_guard<std::mutex> lock(state.mutex);
      CoalesceTextureUploads(uploads, std::move(state.pending_uploads));
      state.pending_uploads = std::move(uploads);
    }
  }
}

void CaptureReset() {
  CaptureState& state = GetState();
  std::lock_guard<std::mutex> lock(state.mutex);
  state.current_frame.Clear();
  state.pending_uploads.clear();
  state.pending_draw.active = false;
  state.uploaded_tex_keys.clear();
  state.dirty_tex_addrs.clear();
  state.rt_alias_addrs.clear();
  state.current_rt_w = kDefaultRtWidth;
  state.current_rt_h = kDefaultRtHeight;
  g_capture_tex_failed.store(0u, std::memory_order_relaxed);
  g_capture_tex_fail_logged.store(0u, std::memory_order_relaxed);
}

uint64_t CaptureGetTexFailedCount() noexcept {
  return g_capture_tex_failed.load(std::memory_order_relaxed);
}

}  // namespace doa4::native_render
