// Pure >60 FPS policy, prediction constant extraction/patching, and stateful RT analysis helpers
// for the doa4_native renderer. Standalone C++23 header with zero SDL or Win32 dependencies;
// POSIX-testable with -DREX_UNLOCKED_HOST_TEST=1.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <vector>

#include <rex/gpu/unlocked/mode.h>
#include <rex/gpu/unlocked/pacing.h>
#include <rex/gpu/unlocked/pairing.h>
#include <rex/gpu/unlocked/predict_math.h>
#include <rex/gpu/unlocked/scene.h>

#include "render/doa4_native_3d.h"
#include "render/doa4_native_config.h"
#include "render/doa4_native_ucode_common.h"

namespace doa4::native_render {

inline constexpr uint32_t kMaxNativeExtraPasses = 5u;
inline constexpr float kNativeCameraCutThreshold = 3.0f;
inline constexpr float kNativeDrawStepThreshold = 2.0f;

// Xenos float4 register index corresponding to each bit in DrawConsts::used (7 x 4x4 groups):
//   0..3:   c21-c24 (rigid MVP / main camera VP)
//   4..7:   c50-c53 (bone 0 world matrix)
//   8..11:  c54-c57 (bone 1 world matrix)
//   12..15: c58-c61 (bone 2 world matrix)
//   16..19: c62-c65 (bone 3 world matrix)
//   20..23: c29-c32 (skinned / reflection / world-space camera VP)
//   24..27: c12-c15 (shadow-map MVP)
inline constexpr uint32_t kPredXenosRegIndices[rex::gpu::unlocked::kPredRegCount] = {
    21u, 22u, 23u, 24u,  //
    50u, 51u, 52u, 53u,  //
    54u, 55u, 56u, 57u,  //
    58u, 59u, 60u, 61u,  //
    62u, 63u, 64u, 65u,  //
    29u, 30u, 31u, 32u,  //
    12u, 13u, 14u, 15u,  //
};

// VSync-only displays below 90 Hz cannot present intermediate predicted frames without blocking
// the 60 Hz guest cadence; >= 90 Hz VSync-only displays (e.g. 120 Hz ProMotion / 144 Hz Wayland)
// stay active with extra passes clamped to floor(display_hz / 60) - 1.
constexpr bool ShouldStandDownForNativeVsync(NativePresentMode mode, float display_hz) noexcept {
  return mode == NativePresentMode::kVsync && !(display_hz >= 90.0f);
}

// Stand down >60 FPS predicted sub-frames whenever the window is unfocused, minimized, or
// occluded so background windows (e.g. while switching to OBS/Discord) keep smooth 60 Hz real
// presentation without hammering 240+ FPS predicted presents into DWM or capture hooks.
constexpr bool ShouldStandDownPredictionForWindowState(bool focused,
                                                       bool minimized,
                                                       bool occluded) noexcept {
  return !focused || minimized || occluded;
}

inline constexpr double kSubmitStallFenceDiscardMs = 2.0;

// When a swapchain fence is already signaled on return from SDL_SubmitGPUCommandBufferAndAcquireFence,
// a long CPU submit stall (e.g. OBS/DWM blocking IDXGISwapChain::Present) makes the submit-to-return
// wall duration an upper bound contaminated by CPU blocking rather than true GPU execution time.
// Fast GPUs whose non-blocking Present returns within kSubmitStallFenceDiscardMs still record valid
// GPU samples; stalled submits discard the GPU sample instead of poisoning BudgetGuard EWMAs.
constexpr bool ShouldObserveImmediateFenceWallMs(double submit_cpu_ms) noexcept {
  return submit_cpu_ms >= 0.0 && submit_cpu_ms <= kSubmitStallFenceDiscardMs;
}

// Computes the target number of predicted extra passes per 60 Hz simulation tick.
inline uint32_t ComputeNativeTargetExtraPasses(rex::gpu::unlocked::Rate rate,
                                               NativePresentMode mode,
                                               float display_hz) noexcept {
  if (rate == rex::gpu::unlocked::Rate::k60) {
    return 0u;
  }
  if (ShouldStandDownForNativeVsync(mode, display_hz)) {
    return 0u;
  }
  const uint32_t base = rex::gpu::unlocked::TargetExtraPasses(rate);
  uint32_t hz_extra = 0u;
  if (std::isfinite(display_hz) && display_hz >= 60.0f) {
    const float max_hz = 60.0f * static_cast<float>(kMaxNativeExtraPasses + 1u);
    const float clamped_hz = std::min(display_hz, max_hz);
    const float rounded_hz = std::floor(clamped_hz + 1.0f);
    const uint32_t mult = static_cast<uint32_t>(rounded_hz / 60.0f);
    hz_extra = (mult > 1u) ? (mult - 1u) : 0u;
  }
  if (mode == NativePresentMode::kVsync) {
    if (rate == rex::gpu::unlocked::Rate::kUnlocked) {
      return std::min(hz_extra, kMaxNativeExtraPasses);
    }
    return std::min(std::min(base, hz_extra), kMaxNativeExtraPasses);
  }
  if (rate == rex::gpu::unlocked::Rate::kUnlocked) {
    return std::min(std::max(base, hz_extra), kMaxNativeExtraPasses);
  }
  return std::min(base, kMaxNativeExtraPasses);
}

// Builds the 28-bit DrawConsts::used bitmask from a vertex shader's compacted const_ranges,
// or from its uncompacted const_vec4_count when const_ranges is empty.
inline uint32_t ComputePredRegUsedMask(std::span<const XenosConstSlotRange> const_ranges,
                                       uint32_t const_vec4_count) noexcept {
  uint32_t mask = 0u;
  if (!const_ranges.empty()) {
    for (uint32_t bit = 0u; bit < rex::gpu::unlocked::kPredRegCount; ++bit) {
      const uint32_t reg = kPredXenosRegIndices[bit];
      for (const XenosConstSlotRange& r : const_ranges) {
        const uint32_t start = static_cast<uint32_t>(r.guest_start);
        const uint32_t end = start + static_cast<uint32_t>(r.count);
        if (reg >= start && reg < end) {
          mask |= (1u << bit);
          break;
        }
      }
    }
  } else {
    for (uint32_t bit = 0u; bit < rex::gpu::unlocked::kPredRegCount; ++bit) {
      if (kPredXenosRegIndices[bit] < const_vec4_count) {
        mask |= (1u << bit);
      }
    }
  }
  return mask;
}

// Builds the exact 28-bit DrawConsts::used bitmask from ScanStaticConstUsage (matching Xenos
// Shader::ConstantRegisterMap::GetPackedFloatConstantIndex). Unlike compacted const_ranges,
// this never marks unused registers when packed_vec4_count == full_vec4_count or when a shader
// reads zero float constants.
inline uint32_t ComputePredRegUsedMaskFromStaticUsage(
    const ucode_detail::StaticConstUsage& usage) noexcept {
  if (usage.has_dynamic_const) {
    return (1u << rex::gpu::unlocked::kPredRegCount) - 1u;
  }
  if (!usage.ok || !usage.has_const) {
    return 0u;
  }
  uint32_t mask = 0u;
  for (uint32_t bit = 0u; bit < rex::gpu::unlocked::kPredRegCount; ++bit) {
    const uint32_t reg = kPredXenosRegIndices[bit];
    if (reg < 256u && usage.used[reg]) {
      mask |= (1u << bit);
    }
  }
  return mask;
}

inline uint32_t ComputePredRegUsedMaskFromUcode(const uint32_t* host_ucode_dwords,
                                                uint32_t ucode_dword_count) noexcept {
  return ComputePredRegUsedMaskFromStaticUsage(
      ucode_detail::ScanStaticConstUsage(host_ucode_dwords, ucode_dword_count));
}

inline constexpr uint32_t kPredBoneRowsMask = 0x000FFFF0u;  // groups 1..4: c50-c65 (bits 4..19)
inline constexpr double kBoneDetMinAbs = 1e-4;
inline constexpr double kBoneDetStepRatioMin = 0.5;
inline constexpr double kBoneDetStepRatioMax = 2.0;
inline constexpr double kBoneDetExtrapRatioMin = 0.25;
inline constexpr double kBoneDetExtrapRatioMax = 3.0;

struct NativeDrawCap {
  rex::gpu::unlocked::DrawKey key{};
  float regs[rex::gpu::unlocked::kPredFloatCount]{};
  uint32_t used = 0u;
};

struct NativeCaptureSlot {
  uint32_t swap = UINT32_MAX;
  std::vector<NativeDrawCap> draws;
  float cam[16]{};
  bool cam_computed = false;
  bool have_cam = false;

  void Reset() noexcept {
    swap = UINT32_MAX;
    draws.clear();
    std::memset(cam, 0, sizeof(cam));
    cam_computed = false;
    have_cam = false;
  }
};

struct NativeDrawPredPlan {
  uint32_t partner = rex::gpu::unlocked::kNoPartner;
  uint32_t rows = 0u;
  bool camera_fallback = false;
  float group_damp[rex::gpu::unlocked::kPredGroupCount]{1.0f, 1.0f, 1.0f, 1.0f,
                                                        1.0f, 1.0f, 1.0f};
};

struct NativePredictedPlan {
  rex::gpu::unlocked::StandDown status = rex::gpu::unlocked::StandDown::kOff;
  float cam_n[16]{};
  float cam_p[16]{};
  float cam_damp = 1.0f;
  std::vector<NativeDrawPredPlan> draws;
  uint32_t paired_count = 0u;
  uint32_t fallback_count = 0u;
  uint32_t patched_draw_count = 0u;
};

struct NativePredConstPatch {
  std::vector<uint32_t> draw_override_offset;
  std::vector<float> patched_const_pool;

  void Clear() noexcept {
    draw_override_offset.clear();
    patched_const_pool.clear();
  }
};

struct NativeStatefulRtScan {
  std::vector<uint32_t> protected_color_aliases;
  std::vector<uint32_t> protected_depth_aliases;
  std::vector<uint32_t> partial_color_aliases;
  std::vector<uint32_t> partial_depth_aliases;
  std::vector<uint32_t> protected_offscreen_rts;
  bool has_persistent_offscreen_load = false;

  static bool ContainsAddr(const std::vector<uint32_t>& list, uint32_t addr) noexcept {
    for (uint32_t v : list) {
      if (v == addr) {
        return true;
      }
    }
    return false;
  }

  bool IsColorAliasProtected(uint32_t addr) const noexcept {
    return addr != 0u && ContainsAddr(protected_color_aliases, addr);
  }
  bool IsDepthAliasProtected(uint32_t addr) const noexcept {
    return addr != 0u && ContainsAddr(protected_depth_aliases, addr);
  }
  bool IsColorAliasPartial(uint32_t addr) const noexcept {
    return addr != 0u && ContainsAddr(partial_color_aliases, addr);
  }
  bool IsDepthAliasPartial(uint32_t addr) const noexcept {
    return addr != 0u && ContainsAddr(partial_depth_aliases, addr);
  }
  bool IsOffscreenRtProtected(uint32_t addr) const noexcept {
    return addr != 0u && ContainsAddr(protected_offscreen_rts, addr);
  }

  void Clear() noexcept {
    protected_color_aliases.clear();
    protected_depth_aliases.clear();
    partial_color_aliases.clear();
    partial_depth_aliases.clear();
    protected_offscreen_rts.clear();
    has_persistent_offscreen_load = false;
  }
};

namespace unlocked_detail {

inline constexpr uint32_t kClearColorMask = 0x0Fu;

inline double Det3x3FromMat4Rows(const float* m16) noexcept {
  const double a00 = static_cast<double>(m16[0]);
  const double a01 = static_cast<double>(m16[1]);
  const double a02 = static_cast<double>(m16[2]);
  const double a10 = static_cast<double>(m16[4]);
  const double a11 = static_cast<double>(m16[5]);
  const double a12 = static_cast<double>(m16[6]);
  const double a20 = static_cast<double>(m16[8]);
  const double a21 = static_cast<double>(m16[9]);
  const double a22 = static_cast<double>(m16[10]);
  return a00 * (a11 * a22 - a12 * a21) - a01 * (a10 * a22 - a12 * a20) +
         a02 * (a10 * a21 - a11 * a20);
}

inline double Det3x3Extrapolated(const float* n16, const float* p16, double t) noexcept {
  const double a00 =
      static_cast<double>(n16[0]) + t * (static_cast<double>(n16[0]) - static_cast<double>(p16[0]));
  const double a01 =
      static_cast<double>(n16[1]) + t * (static_cast<double>(n16[1]) - static_cast<double>(p16[1]));
  const double a02 =
      static_cast<double>(n16[2]) + t * (static_cast<double>(n16[2]) - static_cast<double>(p16[2]));
  const double a10 =
      static_cast<double>(n16[4]) + t * (static_cast<double>(n16[4]) - static_cast<double>(p16[4]));
  const double a11 =
      static_cast<double>(n16[5]) + t * (static_cast<double>(n16[5]) - static_cast<double>(p16[5]));
  const double a12 =
      static_cast<double>(n16[6]) + t * (static_cast<double>(n16[6]) - static_cast<double>(p16[6]));
  const double a20 =
      static_cast<double>(n16[8]) + t * (static_cast<double>(n16[8]) - static_cast<double>(p16[8]));
  const double a21 =
      static_cast<double>(n16[9]) + t * (static_cast<double>(n16[9]) - static_cast<double>(p16[9]));
  const double a22 = static_cast<double>(n16[10]) +
                     t * (static_cast<double>(n16[10]) - static_cast<double>(p16[10]));
  return a00 * (a11 * a22 - a12 * a21) - a01 * (a10 * a22 - a12 * a20) +
         a02 * (a10 * a21 - a11 * a20);
}

inline bool IsFullDestResolve(const ResolveCmd& r) noexcept {
  if (r.has_dest_point && (r.dest_point[0] != 0 || r.dest_point[1] != 0)) {
    return false;
  }
  if (!r.has_src_rect) {
    return true;
  }
  const int64_t sw = static_cast<int64_t>(r.src_rect[2]) - static_cast<int64_t>(r.src_rect[0]);
  const int64_t sh = static_cast<int64_t>(r.src_rect[3]) - static_cast<int64_t>(r.src_rect[1]);
  if (sw <= 0 || sh <= 0) {
    return false;
  }
  return (r.dest_w == 0u || static_cast<uint64_t>(sw) >= static_cast<uint64_t>(r.dest_w)) &&
         (r.dest_h == 0u || static_cast<uint64_t>(sh) >= static_cast<uint64_t>(r.dest_h));
}

template <size_t InlineCap>
struct SmallAddrSet {
  uint32_t inline_items[InlineCap]{};
  size_t inline_count = 0u;
  std::vector<uint32_t> overflow;

  bool Contains(uint32_t addr) const noexcept {
    for (size_t i = 0u; i < inline_count; ++i) {
      if (inline_items[i] == addr) {
        return true;
      }
    }
    return NativeStatefulRtScan::ContainsAddr(overflow, addr);
  }

  void Insert(uint32_t addr) {
    if (addr == 0u || Contains(addr)) {
      return;
    }
    if (inline_count < InlineCap) {
      inline_items[inline_count++] = addr;
    } else {
      overflow.push_back(addr);
    }
  }
};

}  // namespace unlocked_detail

// Verifies that linear component-wise extrapolation of a 3x3 bone transform (c50-c65) neither
// flips handedness nor explodes/collapses volume (e.g. 90-180 deg wall-kick facing snaps or
// bone-slot swaps that pass DrawStep <= 2.0 yet scale/twist skinned vertices into a vortex).
// Degenerate/non-matrix registers (|det(N)| <= kBoneDetMinAbs) are left untouched.
inline bool IsBoneMatrixExtrapolationSafe(const float* n16,
                                          const float* p16,
                                          double group_damp = 1.0) noexcept {
  if (n16 == nullptr || p16 == nullptr) {
    return false;
  }
  const double det_n = unlocked_detail::Det3x3FromMat4Rows(n16);
  if (!std::isfinite(det_n) || std::fabs(det_n) <= kBoneDetMinAbs) {
    return true;
  }
  const double det_p = unlocked_detail::Det3x3FromMat4Rows(p16);
  if (!std::isfinite(det_p) || std::fabs(det_p) <= kBoneDetMinAbs) {
    return false;
  }
  const double step_ratio = det_n / det_p;
  if (!(step_ratio >= kBoneDetStepRatioMin && step_ratio <= kBoneDetStepRatioMax)) {
    return false;
  }
  const double d = std::isfinite(group_damp) ? std::clamp(group_damp, 0.0, 1.0) : 1.0;
  for (double base_t : {0.5, 0.75}) {
    const double det_ext = unlocked_detail::Det3x3Extrapolated(n16, p16, base_t * d);
    if (!std::isfinite(det_ext)) {
      return false;
    }
    const double ratio = det_ext / det_n;
    if (!(ratio >= kBoneDetExtrapRatioMin && ratio <= kBoneDetExtrapRatioMax)) {
      return false;
    }
  }
  return true;
}

// Extracts compact predicted VS constant snapshots for every 3D draw in `d3d`.
// `lookup_meta(draw, out_vs_key, out_ps_key, out_used_mask)` resolves shader IDs and the 28-bit
// register mask without allocating or compiling.
template <typename MetaLookupFn>
inline void BuildNativeCaptureSlot(uint32_t swap,
                                   const Native3DFrameData& d3d,
                                   MetaLookupFn&& lookup_meta,
                                   NativeCaptureSlot& out) {
  out.Reset();
  out.swap = swap;
  out.draws.resize(d3d.draws_3d.size());
  const size_t pool_size = d3d.const_pool.size();
  for (size_t i = 0u; i < d3d.draws_3d.size(); ++i) {
    const Draw3DCmd& draw = d3d.draws_3d[i];
    NativeDrawCap& cap = out.draws[i];
    uint64_t vs_key = static_cast<uint64_t>(draw.vs_handle);
    uint64_t ps_key = static_cast<uint64_t>(draw.ps_handle);
    uint32_t used_mask = 0u;
    lookup_meta(draw, vs_key, ps_key, used_mask);
    cap.key = rex::gpu::unlocked::DrawKey{
        vs_key,
        ps_key,
        static_cast<uint32_t>(draw.topology),
        draw.is_indexed ? draw.index_count : draw.vertex_count,
    };

    const uint32_t avail_floats =
        (draw.vs_const_offset < pool_size)
            ? static_cast<uint32_t>(
                  std::min<size_t>(draw.vs_const_count, pool_size - draw.vs_const_offset))
            : 0u;
    const float* src = (avail_floats > 0u) ? (d3d.const_pool.data() + draw.vs_const_offset) : nullptr;
    uint32_t effective_used = 0u;
    for (uint32_t r = 0u; r < rex::gpu::unlocked::kPredRegCount; ++r) {
      const uint32_t reg_float_off = kPredXenosRegIndices[r] * 4u;
      if (src != nullptr && (used_mask & (1u << r)) != 0u && reg_float_off + 4u <= avail_floats) {
        std::memcpy(&cap.regs[r * 4u], src + reg_float_off, 4u * sizeof(float));
        effective_used |= (1u << r);
      } else {
        cap.regs[r * 4u + 0u] = 0.0f;
        cap.regs[r * 4u + 1u] = 0.0f;
        cap.regs[r * 4u + 2u] = 0.0f;
        cap.regs[r * 4u + 3u] = 0.0f;
      }
    }
    cap.used = effective_used;
  }
}

// Pairs tick N (`cur`) with tick N-1 (`prev`), detects camera cuts and per-draw jumps, computes
// per-group reversal damping when `prev2` is available, and identifies camera-fallback rows for
// unpaired draws carrying the tick's global camera VP. Reuses all caller-owned scratch/vectors.
inline void BuildNativePredictedPlan(
    NativeCaptureSlot& cur,
    NativeCaptureSlot& prev,
    const NativeCaptureSlot* prev2,
    std::span<const uint32_t> prev_partners,
    double damp,
    rex::gpu::unlocked::PairScratch& pair_scratch,
    rex::gpu::unlocked::CameraScratch& cam_scratch,
    std::vector<rex::gpu::unlocked::DrawConsts>& view_cur,
    std::vector<rex::gpu::unlocked::DrawConsts>& view_prev,
    std::vector<uint32_t>& cur_partners_out,
    NativePredictedPlan& out_plan) {
  out_plan.status = rex::gpu::unlocked::StandDown::kOff;
  std::memset(out_plan.cam_n, 0, sizeof(out_plan.cam_n));
  std::memset(out_plan.cam_p, 0, sizeof(out_plan.cam_p));
  out_plan.cam_damp = 1.0f;
  out_plan.draws.clear();
  out_plan.paired_count = 0u;
  out_plan.fallback_count = 0u;
  out_plan.patched_draw_count = 0u;

  if (prev.swap == UINT32_MAX) {
    cur_partners_out.clear();
    out_plan.status = rex::gpu::unlocked::StandDown::kNoPrevTick;
    return;
  }

  view_cur.resize(cur.draws.size());
  for (size_t i = 0u; i < cur.draws.size(); ++i) {
    view_cur[i] =
        rex::gpu::unlocked::DrawConsts{cur.draws[i].key, cur.draws[i].regs, cur.draws[i].used};
  }
  view_prev.resize(prev.draws.size());
  for (size_t i = 0u; i < prev.draws.size(); ++i) {
    view_prev[i] =
        rex::gpu::unlocked::DrawConsts{prev.draws[i].key, prev.draws[i].regs, prev.draws[i].used};
  }

  if (!cur.cam_computed) {
    cur.have_cam = rex::gpu::unlocked::SelectCamera(view_cur, cur.cam, cam_scratch);
    cur.cam_computed = true;
  }
  if (!prev.cam_computed) {
    prev.have_cam = rex::gpu::unlocked::SelectCamera(view_prev, prev.cam, cam_scratch);
    prev.cam_computed = true;
  }
  if (!cur.have_cam || !prev.have_cam) {
    cur_partners_out.clear();
    out_plan.status = rex::gpu::unlocked::StandDown::kNoCamera;
    return;
  }

  const float cam_step = rex::gpu::unlocked::CameraStep(cur.cam, prev.cam);
  if (rex::gpu::unlocked::IsCut(cam_step, kNativeCameraCutThreshold)) {
    cur_partners_out.clear();
    out_plan.status = rex::gpu::unlocked::StandDown::kCut;
    return;
  }

  std::memcpy(out_plan.cam_n, cur.cam, sizeof(out_plan.cam_n));
  std::memcpy(out_plan.cam_p, prev.cam, sizeof(out_plan.cam_p));
  const bool have_prev2 = (prev2 != nullptr && prev2->swap != UINT32_MAX);
  if (have_prev2 && prev2->have_cam) {
    out_plan.cam_damp =
        static_cast<float>(rex::gpu::unlocked::DampFor(cur.cam, prev.cam, prev2->cam, 16u, damp));
  }

  rex::gpu::unlocked::PairByConstants(view_cur, view_prev, cur_partners_out, pair_scratch);

  static constexpr uint32_t kIdentityPacked[rex::gpu::unlocked::kPredRegCount] = {
      0u,  1u,  2u,  3u,  4u,  5u,  6u,  7u,  8u,  9u,  10u, 11u, 12u, 13u,
      14u, 15u, 16u, 17u, 18u, 19u, 20u, 21u, 22u, 23u, 24u, 25u, 26u, 27u,
  };

  out_plan.draws.resize(cur.draws.size());
  for (size_t i = 0u; i < cur.draws.size(); ++i) {
    NativeDrawPredPlan dp{};
    const uint32_t partner =
        (i < cur_partners_out.size()) ? cur_partners_out[i] : rex::gpu::unlocked::kNoPartner;
    if (partner != rex::gpu::unlocked::kNoPartner && partner < prev.draws.size()) {
      dp.partner = partner;
      const uint32_t both = cur.draws[i].used & prev.draws[partner].used;
      if (both != 0u) {
        const float draw_step = rex::gpu::unlocked::DrawStep(view_cur[i], view_prev[partner]);
        if (draw_step <= kNativeDrawStepThreshold) {
          dp.rows = both;
          if (have_prev2 && partner < prev_partners.size()) {
            const uint32_t pp = prev_partners[partner];
            if (pp != rex::gpu::unlocked::kNoPartner && pp < prev2->draws.size()) {
              for (uint32_t g = 0u; g < rex::gpu::unlocked::kPredGroupCount; ++g) {
                const uint32_t gbase = g * 4u;
                const uint32_t gmask = 0xFu << gbase;
                const uint32_t group_rows = dp.rows & gmask;
                if (group_rows == 0u || (prev2->draws[pp].used & group_rows) != group_rows) {
                  continue;
                }
                if (group_rows == gmask) {
                  dp.group_damp[g] = static_cast<float>(rex::gpu::unlocked::DampFor(
                      cur.draws[i].regs + g * 16u, prev.draws[partner].regs + g * 16u,
                      prev2->draws[pp].regs + g * 16u, 16u, damp));
                } else {
                  float n_buf[16]{};
                  float p_buf[16]{};
                  float pp_buf[16]{};
                  size_t packed = 0u;
                  for (uint32_t r = 0u; r < 4u; ++r) {
                    if ((group_rows & (1u << (gbase + r))) == 0u) {
                      continue;
                    }
                    const size_t src_off = static_cast<size_t>(gbase + r) * 4u;
                    std::memcpy(n_buf + packed, &cur.draws[i].regs[src_off], 4u * sizeof(float));
                    std::memcpy(p_buf + packed, &prev.draws[partner].regs[src_off],
                                4u * sizeof(float));
                    std::memcpy(pp_buf + packed, &prev2->draws[pp].regs[src_off],
                                4u * sizeof(float));
                    packed += 4u;
                  }
                  dp.group_damp[g] = static_cast<float>(
                      rex::gpu::unlocked::DampFor(n_buf, p_buf, pp_buf, packed, damp));
                }
              }
            }
          }
          // Hold all 4 bone groups (c50-c65) at tick N if any bone's 3x3 linear extrapolation
          // flips handedness or explodes/collapses volume, while keeping world camera VP (c29-c32)
          // extrapolated so skinned characters stay locked to the camera without vortex artifacts.
          bool bone_safe = true;
          for (uint32_t g = 1u; g <= 4u; ++g) {
            const uint32_t rot_mask = 0x7u << (g * 4u);
            if ((dp.rows & rot_mask) != rot_mask) {
              continue;
            }
            if (!IsBoneMatrixExtrapolationSafe(cur.draws[i].regs + g * 16u,
                                               prev.draws[partner].regs + g * 16u,
                                               static_cast<double>(dp.group_damp[g]))) {
              bone_safe = false;
              break;
            }
          }
          if (!bone_safe) {
            dp.rows &= ~kPredBoneRowsMask;
          }
          if (dp.rows != 0u) {
            ++out_plan.paired_count;
          }
        }
      }
    } else {
      const uint32_t fb_rows = rex::gpu::unlocked::CameraFallbackRows(
          cur.draws[i].regs, cur.draws[i].used, kIdentityPacked, out_plan.cam_n);
      if (fb_rows != 0u) {
        dp.rows = fb_rows;
        dp.camera_fallback = true;
        dp.group_damp[0] = out_plan.cam_damp;
        dp.group_damp[5] = out_plan.cam_damp;
        ++out_plan.fallback_count;
      }
    }
    if (dp.rows != 0u) {
      ++out_plan.patched_draw_count;
    }
    out_plan.draws[i] = dp;
  }

  out_plan.status = rex::gpu::unlocked::StandDown::kNone;
}

// Writes independent per-draw extrapolated VS constant slices into `out_patch` without mutating
// `d3d.const_pool`. Draws sharing the same `vs_const_offset` receive separate override slices (or
// UINT32_MAX when unpatched).
inline void PatchDrawConstantsForFraction(float t,
                                          const Native3DFrameData& d3d,
                                          const NativeCaptureSlot& cur,
                                          const NativeCaptureSlot& prev,
                                          const NativePredictedPlan& plan,
                                          NativePredConstPatch& out_patch) {
  out_patch.Clear();
  const size_t draw_count = d3d.draws_3d.size();
  out_patch.draw_override_offset.assign(draw_count, UINT32_MAX);
  if (plan.status != rex::gpu::unlocked::StandDown::kNone || !(t > 0.0f)) {
    return;
  }

  const size_t pool_size = d3d.const_pool.size();
  constexpr size_t kMaxOverrideOffset = 0x80000000u;

  for (size_t i = 0u; i < draw_count && i < cur.draws.size() && i < plan.draws.size(); ++i) {
    const NativeDrawPredPlan& dp = plan.draws[i];
    if (dp.rows == 0u) {
      continue;
    }
    const Draw3DCmd& draw = d3d.draws_3d[i];
    if (draw.vs_const_count == 0u || draw.vs_const_offset >= pool_size) {
      continue;
    }
    if (!dp.camera_fallback &&
        (dp.partner == rex::gpu::unlocked::kNoPartner || dp.partner >= prev.draws.size())) {
      continue;
    }
    if (out_patch.patched_const_pool.size() >= kMaxOverrideOffset ||
        draw.vs_const_count > kMaxOverrideOffset - out_patch.patched_const_pool.size()) {
      continue;
    }

    const uint32_t avail_floats =
        static_cast<uint32_t>(std::min<size_t>(draw.vs_const_count, pool_size - draw.vs_const_offset));
    const uint32_t override_off = static_cast<uint32_t>(out_patch.patched_const_pool.size());
    out_patch.patched_const_pool.resize(out_patch.patched_const_pool.size() + draw.vs_const_count,
                                        0.0f);
    float* dst = out_patch.patched_const_pool.data() + override_off;
    std::memcpy(dst, d3d.const_pool.data() + draw.vs_const_offset,
                static_cast<size_t>(avail_floats) * sizeof(float));

    bool any_patched = false;
    if (dp.camera_fallback) {
      uint32_t pred_bits[rex::gpu::unlocked::kPredFloatCount]{};
      rex::gpu::unlocked::PredictCameraFallbackRows(plan.cam_n, plan.cam_p, dp.rows,
                                                    t * plan.cam_damp, pred_bits);
      for (uint32_t r = 0u; r < rex::gpu::unlocked::kPredRegCount; ++r) {
        if ((dp.rows & (1u << r)) == 0u) {
          continue;
        }
        const uint32_t reg_float_off = kPredXenosRegIndices[r] * 4u;
        if (reg_float_off + 4u > avail_floats) {
          continue;
        }
        std::memcpy(dst + reg_float_off, &pred_bits[r * 4u], 4u * sizeof(uint32_t));
        any_patched = true;
      }
    } else {
      const NativeDrawCap& nc = cur.draws[i];
      const NativeDrawCap& pc = prev.draws[dp.partner];
      for (uint32_t r = 0u; r < rex::gpu::unlocked::kPredRegCount; ++r) {
        if ((dp.rows & (1u << r)) == 0u) {
          continue;
        }
        const uint32_t reg_float_off = kPredXenosRegIndices[r] * 4u;
        if (reg_float_off + 4u > avail_floats) {
          continue;
        }
        const uint32_t g = r >> 2u;
        const float tr = t * dp.group_damp[g];
        for (uint32_t k = 0u; k < 4u; ++k) {
          uint32_t n_bits = 0u;
          uint32_t p_bits = 0u;
          std::memcpy(&n_bits, &nc.regs[r * 4u + k], sizeof(uint32_t));
          std::memcpy(&p_bits, &pc.regs[r * 4u + k], sizeof(uint32_t));
          const uint32_t pred = rex::gpu::unlocked::PredictBits(n_bits, p_bits, tr);
          std::memcpy(&dst[reg_float_off + k], &pred, sizeof(uint32_t));
        }
        any_patched = true;
      }
    }

    if (any_patched) {
      out_patch.draw_override_offset[i] = override_off;
    } else {
      out_patch.patched_const_pool.resize(override_off);
    }
  }
}

// Scans a frame's command list to flag color/depth RT aliases that are read before a full-dest
// resolve or written by a partial resolve (so predicted passes redirect writes to scratch targets),
// and detects draws to an offscreen color RT before any full color clear on that RT in this frame.
inline void AnalyzeFrameStatefulRts(const NativeFrameBundle& bundle, NativeStatefulRtScan& out) {
  out.Clear();
  unlocked_detail::SmallAddrSet<64u> full_resolved_color;
  unlocked_detail::SmallAddrSet<32u> full_resolved_depth;
  unlocked_detail::SmallAddrSet<32u> cleared_offscreen_rts;
  uint32_t active_rt_key = 0u;

  auto push_unique = [](std::vector<uint32_t>& vec, uint32_t addr) {
    if (addr != 0u && !NativeStatefulRtScan::ContainsAddr(vec, addr)) {
      vec.push_back(addr);
    }
  };
  auto note_sample = [&](uint32_t addr, bool is_depth) {
    if (addr == 0u) {
      return;
    }
    if (is_depth) {
      if (!full_resolved_depth.Contains(addr)) {
        push_unique(out.protected_depth_aliases, addr);
      }
    } else {
      if (!full_resolved_color.Contains(addr)) {
        push_unique(out.protected_color_aliases, addr);
      }
    }
  };
  auto note_offscreen_write = [&]() {
    if (active_rt_key != 0u && !cleared_offscreen_rts.Contains(active_rt_key)) {
      push_unique(out.protected_offscreen_rts, active_rt_key);
      out.has_persistent_offscreen_load = true;
    }
  };

  const NativeFrameCommands& cmds = bundle.cmds;
  const Native3DFrameData& d3d = bundle.d3d;
  for (const NativeCmdEntry& entry : cmds.order) {
    switch (entry.type) {
      case NativeCmdType::kSetRt: {
        if (entry.index >= cmds.set_rts.size()) {
          break;
        }
        const SetRenderTargetCmd& rt = cmds.set_rts[entry.index];
        active_rt_key = (!rt.has_color_target || rt.is_main_rt) ? 0u : rt.rt_guest_addr;
        break;
      }
      case NativeCmdType::kClear: {
        if (entry.index >= cmds.clears.size()) {
          break;
        }
        const ClearCmd& clr = cmds.clears[entry.index];
        if (active_rt_key != 0u && (clr.flags & unlocked_detail::kClearColorMask) != 0u) {
          if (!clr.has_rect) {
            cleared_offscreen_rts.Insert(active_rt_key);
          } else {
            note_offscreen_write();
          }
        }
        break;
      }
      case NativeCmdType::kResolve: {
        if (entry.index >= cmds.resolves.size()) {
          break;
        }
        const ResolveCmd& r = cmds.resolves[entry.index];
        if (r.dest_tex_addr != 0u) {
          if (unlocked_detail::IsFullDestResolve(r)) {
            if (r.is_depth) {
              full_resolved_depth.Insert(r.dest_tex_addr);
            } else {
              full_resolved_color.Insert(r.dest_tex_addr);
            }
          } else {
            if (r.is_depth) {
              push_unique(out.partial_depth_aliases, r.dest_tex_addr);
              push_unique(out.protected_depth_aliases, r.dest_tex_addr);
            } else {
              push_unique(out.partial_color_aliases, r.dest_tex_addr);
              push_unique(out.protected_color_aliases, r.dest_tex_addr);
            }
          }
        }
        if (active_rt_key != 0u && (r.clear_flags & unlocked_detail::kClearColorMask) != 0u) {
          // If this offscreen color RT was not cleared earlier in the frame, resolving with
          // color clear_flags clears/overwrites previous-frame content; protect it before
          // marking it cleared for subsequent draws.
          note_offscreen_write();
          cleared_offscreen_rts.Insert(active_rt_key);
        }
        break;
      }
      case NativeCmdType::kDraw2D: {
        if (entry.index >= cmds.draws.size()) {
          break;
        }
        const Draw2DCmd& d = cmds.draws[entry.index];
        if (d.blend_key.write_mask != 0u) {
          note_offscreen_write();
        }
        for (uint32_t slot = 0u; slot < 3u; ++slot) {
          note_sample(d.tex_rt_aliases[slot], false);
        }
        break;
      }
      case NativeCmdType::kDraw3D: {
        if (entry.index >= d3d.draws_3d.size()) {
          break;
        }
        const Draw3DCmd& d = d3d.draws_3d[entry.index];
        if (d.raster_key.cull_mode == 3u) {
          break;
        }
        if (d.ps_handle != 0u && d.blend_key.write_mask != 0u) {
          note_offscreen_write();
        }
        for (uint32_t slot = 0u; slot < 16u; ++slot) {
          if (d.ps_textures[slot].rt_alias != 0u) {
            note_sample(d.ps_textures[slot].rt_alias, d.ps_textures[slot].is_depth_alias);
          }
        }
        for (uint32_t slot = 0u; slot < 4u; ++slot) {
          if (d.vs_textures[slot].rt_alias != 0u) {
            note_sample(d.vs_textures[slot].rt_alias, d.vs_textures[slot].is_depth_alias);
          }
        }
        break;
      }
      case NativeCmdType::kSetDs:
      case NativeCmdType::kEvict:
        break;
    }
  }
}

inline constexpr double kNextTickGuardMs = 2.0;
inline constexpr int64_t kNextTickGuardNs = 2000000LL;
inline constexpr int64_t kSlotGpuGuardNs = 500000LL;
inline constexpr int64_t kTickDurationNs = 16666667LL;

struct NativeBudgetConfig {
  double tick_ms = 1000.0 / 60.0;
  double margin_one_ms = 0.8;
  double margin_multi_ms = 1.8;
  double next_tick_guard_ms = kNextTickGuardMs;
  double rise_alpha = 0.35;
  double fall_alpha = 0.10;
  double skip_decay = 0.99;
  double acquire_stall_threshold_ms = 2.0;
  uint32_t stall_cooldown_ticks = 4u;
  uint32_t multi_backoff_ticks = 120u;
  uint32_t multi_backoff_max_ticks = 600u;
  uint32_t multi_level_decay_ticks = 120u;
  uint32_t late_streak_threshold = 2u;
  uint32_t late_cooldown_ticks = 30u;
  uint32_t late_cooldown_max_ticks = 240u;
  uint32_t probe_interval = 60u;
  double multi_cpu_limit_ms = 2.5;
  uint32_t multi_cpu_streak_threshold = 4u;
  uint32_t rollback_window_swaps = 30u;
  uint32_t rollback_stepdown_count = 3u;
  uint32_t rollback_storm_count = 8u;
  uint32_t rollback_cooldown_ticks = 20u;
};

// Fence-driven adaptive headroom guard for SDL_GPU (no hardware timestamp queries).
// Mirrors rex::gpu::unlocked::BudgetGuard's asymmetric EWMA, exponential backoff, miss window,
// CPU-recording guard, and rollback-drain ring semantics, extended up to kMaxNativeExtraPasses (5).
class NativeBudgetGuard {
 public:
  explicit NativeBudgetGuard(NativeBudgetConfig cfg = {}) noexcept : cfg_(cfg) {}

  void Reset() noexcept {
    have_real_ = false;
    have_pred_ = false;
    have_pred_cpu_ = false;
    real_est_ms_ = 0.0;
    pred_est_ms_ = 0.0;
    pred_cpu_est_ms_ = 0.0;
    skipped_streak_ = 0u;
    cooldown_ = 0u;
    last_extra_ = 1u;
    max_extra_cap_ = kMaxNativeExtraPasses;
    multi_backoff_ = 0u;
    multi_backoff_level_ = 0u;
    multi_failed_extra_ = 0u;
    multi_steady_ticks_ = 0u;
    multi_unproven_ = false;
    consecutive_late_ticks_ = 0u;
    consecutive_heavy_cpu_ticks_ = 0u;
    late_backoff_level_ = 0u;
    ClearMisses();
    ClearRollbackDrains();
  }

  void OnSceneEnter() noexcept { Reset(); }

  void ObserveRealFrame(double real_cpu_ms, double real_fence_wall_ms) noexcept {
    if (!IsValidMs(real_cpu_ms) || !IsValidMs(real_fence_wall_ms)) {
      return;
    }
    const double total_ms = std::min(real_cpu_ms + real_fence_wall_ms, cfg_.tick_ms * 2.0);
    if (!have_real_) {
      real_est_ms_ = total_ms;
      have_real_ = true;
      return;
    }
    UpdateEwma(real_est_ms_, total_ms);
  }

  void ObservePredFrame(double pred_cpu_ms,
                        double pred_fence_wall_ms,
                        uint32_t extra_count) noexcept {
    bool updated_any = false;
    if (IsValidMs(pred_fence_wall_ms)) {
      const double clamped_wall = std::min(pred_fence_wall_ms, cfg_.tick_ms * 2.0);
      if (!have_pred_) {
        pred_est_ms_ = clamped_wall;
        have_pred_ = true;
      } else {
        UpdateEwma(pred_est_ms_, clamped_wall);
      }
      updated_any = true;
    }
    if (IsValidMs(pred_cpu_ms)) {
      const double clamped_cpu = std::min(pred_cpu_ms, cfg_.tick_ms * 2.0);
      if (!have_pred_cpu_) {
        pred_cpu_est_ms_ = clamped_cpu;
        have_pred_cpu_ = true;
      } else {
        UpdateEwma(pred_cpu_est_ms_, clamped_cpu);
      }
      updated_any = true;

      const uint32_t count = (extra_count == 0u) ? 1u : std::min(extra_count, kMaxNativeExtraPasses);
      if (count <= 1u || count > max_extra_cap_) {
        consecutive_heavy_cpu_ticks_ = 0u;
      } else if (pred_cpu_ms > cfg_.multi_cpu_limit_ms) {
        ++consecutive_heavy_cpu_ticks_;
        const bool unproven_over = multi_unproven_ && count == max_extra_cap_;
        if (unproven_over || consecutive_heavy_cpu_ticks_ >= cfg_.multi_cpu_streak_threshold) {
          StepDownMulti(count);
          consecutive_heavy_cpu_ticks_ = 0u;
        }
      } else {
        consecutive_heavy_cpu_ticks_ = 0u;
      }
    }
    if (updated_any) {
      skipped_streak_ = 0u;
    }
  }

  void NoteSubmittedExtra(uint32_t extra_count) noexcept {
    last_extra_ = (extra_count == 0u) ? 1u : std::min(extra_count, kMaxNativeExtraPasses);
    if (cfg_.probe_interval > 0u && skipped_streak_ >= cfg_.probe_interval) {
      // Recovery probe: clear stale pre-skip spikes (both GPU and CPU EWMAs) so
      // DecidePredictedSlotAction allows the probe to execute and measure fresh costs.
      if (have_pred_) {
        const double probe_reset_ms = have_real_ ? std::max(real_est_ms_ * 0.75, 1.5) : 2.0;
        pred_est_ms_ = std::min(pred_est_ms_, probe_reset_ms);
      }
      if (have_pred_cpu_) {
        pred_cpu_est_ms_ = std::min(pred_cpu_est_ms_, 1.5);
      }
      skipped_streak_ = 0u;
    }
    if (multi_backoff_ > 0u) {
      --multi_backoff_;
      if (multi_backoff_ == 0u && max_extra_cap_ < kMaxNativeExtraPasses) {
        ++max_extra_cap_;
        multi_unproven_ = true;
        if (max_extra_cap_ < kMaxNativeExtraPasses) {
          multi_backoff_ = cfg_.multi_backoff_ticks;
        }
      }
    }
  }

  // Callers must pass disjoint counts (late_or_dropped_count excludes gpu_busy_skips).
  void NoteTickPacing(uint32_t extra_count,
                      uint32_t presented_count,
                      uint32_t late_or_dropped_count,
                      uint32_t gpu_busy_skips) noexcept {
    if (extra_count == 0u) {
      return;
    }
    const uint32_t count = std::min(extra_count, kMaxNativeExtraPasses);
    const uint32_t unpresented = (presented_count < count) ? (count - presented_count) : 0u;
    const uint64_t reported_misses =
        static_cast<uint64_t>(late_or_dropped_count) + static_cast<uint64_t>(gpu_busy_skips);
    const uint32_t missed =
        static_cast<uint32_t>(std::min<uint64_t>(reported_misses, static_cast<uint64_t>(unpresented)));
    if (count > 1u) {
      consecutive_late_ticks_ = 0u;
      if (missed == 0u && presented_count >= count) {
        late_backoff_level_ = 0u;
      }
      if (NoteMisses(count, missed)) {
        ++late_bumps_;
      }
      return;
    }
    if (missed == 0u) {
      if (presented_count > 0u) {
        consecutive_late_ticks_ = 0u;
        late_backoff_level_ = 0u;
      }
      return;
    }
    ++consecutive_late_ticks_;
    if (late_backoff_level_ > 0u || consecutive_late_ticks_ >= cfg_.late_streak_threshold) {
      ++late_bumps_;
      consecutive_late_ticks_ = 0u;
      const uint32_t shift = std::min<uint32_t>(late_backoff_level_, 4u);
      const uint32_t scaled = cfg_.late_cooldown_ticks << shift;
      const uint32_t backoff = std::min<uint32_t>(scaled, cfg_.late_cooldown_max_ticks);
      cooldown_ = std::max(cooldown_, backoff);
      if (late_backoff_level_ < 4u) {
        ++late_backoff_level_;
      }
    }
  }

  void NoteRealFrameAcquireStall(double acquire_ms) noexcept {
    if (!IsValidMs(acquire_ms) || !(acquire_ms >= cfg_.acquire_stall_threshold_ms)) {
      return;
    }
    ++stall_bumps_;
    const uint32_t effective_extra = std::min(last_extra_, max_extra_cap_);
    if (effective_extra > 1u) {
      StepDownMulti(effective_extra);
      return;
    }
    cooldown_ = std::max(cooldown_, cfg_.stall_cooldown_ticks);
    const double clamped_acquire = std::min(acquire_ms, cfg_.tick_ms * 2.0);
    if (have_pred_) {
      pred_est_ms_ = std::min(pred_est_ms_ + clamped_acquire * 0.5, cfg_.tick_ms * 2.0);
    } else {
      pred_est_ms_ = std::max(pred_est_ms_,
                              cfg_.tick_ms - cfg_.margin_one_ms - cfg_.next_tick_guard_ms);
      have_pred_ = true;
    }
  }

  void NoteRollbackDrain(uint32_t current_swap, uint32_t target_extra) noexcept {
    if (target_extra == 0u) {
      return;
    }
    rb_swaps_[rb_next_] = current_swap;
    rb_next_ = (rb_next_ + 1u) % kRollbackRing;
    if (rb_count_ < kRollbackRing) {
      ++rb_count_;
    }
    uint32_t recent = 0u;
    for (uint32_t i = 0u; i < rb_count_; ++i) {
      if ((current_swap - rb_swaps_[i]) <= cfg_.rollback_window_swaps) {
        ++recent;
      }
    }
    const uint32_t effective_cap = std::min(max_extra_cap_, target_extra);
    if (effective_cap > 1u) {
      if (recent >= cfg_.rollback_stepdown_count) {
        ++rollback_bumps_;
        StepDownMulti(effective_cap);
        ClearRollbackDrains();
      }
    } else {
      if (recent >= cfg_.rollback_storm_count) {
        ++rollback_bumps_;
        cooldown_ = std::max(cooldown_, cfg_.rollback_cooldown_ticks);
        ClearRollbackDrains();
      }
    }
  }

  void NoteSkipped() noexcept {
    ++skips_;
    if (cooldown_ > 0u) {
      --cooldown_;
    } else {
      ++skipped_streak_;
    }
    if (have_pred_) {
      const double floor_ms = have_real_ ? real_est_ms_ * 0.75 : 0.5;
      pred_est_ms_ = std::max(floor_ms, pred_est_ms_ * cfg_.skip_decay);
    }
    if (have_pred_cpu_) {
      pred_cpu_est_ms_ = std::max(0.25, pred_cpu_est_ms_ * cfg_.skip_decay);
    }
  }

  uint32_t AllowedExtraPasses(uint32_t target_extra) const noexcept {
    const uint32_t clamped_target = std::min(target_extra, kMaxNativeExtraPasses);
    if (clamped_target == 0u || cooldown_ > 0u) {
      return 0u;
    }
    if (!have_real_ || !have_pred_) {
      if (have_real_ &&
          real_est_ms_ * 1.85 + cfg_.margin_one_ms + cfg_.next_tick_guard_ms > cfg_.tick_ms) {
        return 0u;
      }
      return 1u;
    }
    const double pred_cost = std::max(EstimatedPredTotalMs(), 0.25);
    const double pred_cpu = have_pred_cpu_ ? pred_cpu_est_ms_ : 0.0;
    const double slot_gpu_guard_ms = static_cast<double>(kSlotGpuGuardNs) * 1e-6;
    const double avail_one =
        cfg_.tick_ms - cfg_.margin_one_ms - cfg_.next_tick_guard_ms - real_est_ms_;
    // Slot 0 of a 1-pass schedule fires at tick_ms / 2; require both total pred_cost (against
    // kSlotGpuGuardNs) and pred_cpu (against next_tick_guard_ms) to fit within the remaining
    // half-tick so AllowedExtraPasses never schedules a slot that DecidePredictedSlotAction
    // deterministically rejects as kCancelPastGuard.
    const double slot0_fit_ms = cfg_.tick_ms * 0.5 - slot_gpu_guard_ms;
    const double slot0_cpu_fit_ms = cfg_.tick_ms * 0.5 - cfg_.next_tick_guard_ms;
    const double max_one_cost = std::min(avail_one, slot0_fit_ms);
    if (pred_cost <= max_one_cost && pred_cpu <= slot0_cpu_fit_ms) {
      const uint32_t capped_target = std::min(clamped_target, max_extra_cap_);
      if (capped_target <= 1u) {
        return 1u;
      }
      const double avail_multi =
          cfg_.tick_ms - cfg_.margin_multi_ms - cfg_.next_tick_guard_ms - real_est_ms_;
      if (pred_cost > avail_multi) {
        return 1u;
      }
      const double fit = std::floor(avail_multi / pred_cost);
      uint32_t total = (fit >= 1.0) ? static_cast<uint32_t>(fit) : 1u;
      total = std::min(capped_target, total);
      // Ensure the final slot (firing at tick_ms * total / (total + 1)) fits both the GPU guard
      // (kSlotGpuGuardNs) and UI guard (next_tick_guard_ms) checked by DecidePredictedSlotAction.
      while (total > 1u) {
        const double slot_rem_ms = cfg_.tick_ms / static_cast<double>(total + 1u);
        const double last_slot_gpu_rem_ms = slot_rem_ms - slot_gpu_guard_ms;
        const double last_slot_ui_rem_ms = slot_rem_ms - cfg_.next_tick_guard_ms;
        if (pred_cost <= last_slot_gpu_rem_ms && pred_cpu <= last_slot_ui_rem_ms) {
          break;
        }
        --total;
      }
      return total;
    }
    if (cfg_.probe_interval > 0u && skipped_streak_ >= cfg_.probe_interval && avail_one >= 1.5) {
      return 1u;
    }
    return 0u;
  }

  double EstimatedPredTotalMs() const noexcept {
    if (have_pred_ && have_pred_cpu_) {
      return pred_est_ms_ + pred_cpu_est_ms_;
    }
    if (have_pred_) {
      return pred_est_ms_;
    }
    if (have_pred_cpu_) {
      return pred_cpu_est_ms_;
    }
    if (have_real_) {
      return std::max(real_est_ms_, 2.0);
    }
    return 4.0;
  }

  uint32_t max_extra_cap() const noexcept { return max_extra_cap_; }
  double real_est_ms() const noexcept { return real_est_ms_; }
  double pred_est_ms() const noexcept { return pred_est_ms_; }
  double pred_cpu_est_ms() const noexcept { return pred_cpu_est_ms_; }
  uint32_t cooldown() const noexcept { return cooldown_; }
  uint64_t skips() const noexcept { return skips_; }
  uint64_t stall_bumps() const noexcept { return stall_bumps_; }
  uint64_t late_bumps() const noexcept { return late_bumps_; }
  uint64_t rollback_bumps() const noexcept { return rollback_bumps_; }

 private:
  static bool IsValidMs(double ms) noexcept { return ms >= 0.0 && std::isfinite(ms); }

  void UpdateEwma(double& est, double sample) const noexcept {
    const double alpha = (sample > est) ? cfg_.rise_alpha : cfg_.fall_alpha;
    est += alpha * (sample - est);
  }

  bool NoteMisses(uint32_t count, uint32_t missed) noexcept {
    if (count > max_extra_cap_) {
      return false;
    }
    const uint8_t share = static_cast<uint8_t>((missed * kAllMissed) / count);
    miss_sum_ += static_cast<uint32_t>(share) - static_cast<uint32_t>(misses_[miss_next_]);
    misses_[miss_next_] = share;
    miss_next_ = (miss_next_ + 1u) % kMissWindow;
    const bool failed_again = multi_unproven_ && count == max_extra_cap_ && missed == count;
    if (failed_again || miss_sum_ * 3u >= kMissWindow * kAllMissed) {
      StepDownMulti(count);
      return true;
    }
    if (count == max_extra_cap_) {
      multi_unproven_ = false;
    }
    if (multi_backoff_level_ > 0u && count >= multi_failed_extra_ &&
        ++multi_steady_ticks_ >= cfg_.multi_level_decay_ticks) {
      multi_steady_ticks_ = 0u;
      --multi_backoff_level_;
    }
    return false;
  }

  void StepDownMulti(uint32_t failed_extra) noexcept {
    max_extra_cap_ = (failed_extra > 1u) ? (failed_extra - 1u) : 1u;
    const uint32_t shift = std::min<uint32_t>(multi_backoff_level_, 4u);
    const uint32_t scaled = cfg_.multi_backoff_ticks << shift;
    multi_backoff_ =
        std::max(multi_backoff_, std::min<uint32_t>(scaled, cfg_.multi_backoff_max_ticks));
    if (multi_backoff_level_ < 4u) {
      ++multi_backoff_level_;
    }
    multi_failed_extra_ = failed_extra;
    multi_steady_ticks_ = 0u;
    multi_unproven_ = false;
    ClearMisses();
  }

  void ClearMisses() noexcept {
    misses_.fill(0u);
    miss_sum_ = 0u;
    miss_next_ = 0u;
  }

  void ClearRollbackDrains() noexcept {
    rb_swaps_.fill(0u);
    rb_count_ = 0u;
    rb_next_ = 0u;
  }

  static constexpr uint32_t kMissWindow = 16u;
  static constexpr uint32_t kAllMissed = 60u;  // LCM(1..5): exact share for extra_count 1..5
  static constexpr uint32_t kRollbackRing = 16u;

  NativeBudgetConfig cfg_{};
  bool have_real_ = false;
  bool have_pred_ = false;
  bool have_pred_cpu_ = false;
  double real_est_ms_ = 0.0;
  double pred_est_ms_ = 0.0;
  double pred_cpu_est_ms_ = 0.0;
  uint32_t skipped_streak_ = 0u;
  uint32_t cooldown_ = 0u;
  uint32_t last_extra_ = 1u;
  uint32_t max_extra_cap_ = kMaxNativeExtraPasses;
  uint32_t multi_backoff_ = 0u;
  uint32_t multi_backoff_level_ = 0u;
  uint32_t multi_failed_extra_ = 0u;
  uint32_t multi_steady_ticks_ = 0u;
  bool multi_unproven_ = false;
  uint32_t consecutive_late_ticks_ = 0u;
  uint32_t consecutive_heavy_cpu_ticks_ = 0u;
  std::array<uint8_t, kMissWindow> misses_{};
  uint32_t miss_sum_ = 0u;
  uint32_t miss_next_ = 0u;
  std::array<uint32_t, kRollbackRing> rb_swaps_{};
  uint32_t rb_count_ = 0u;
  uint32_t rb_next_ = 0u;
  uint32_t late_backoff_level_ = 0u;
  uint64_t skips_ = 0u;
  uint64_t stall_bumps_ = 0u;
  uint64_t late_bumps_ = 0u;
  uint64_t rollback_bumps_ = 0u;
};

enum class NativeSlotDecision : uint8_t {
  kWait = 0,
  kPresentNow,
  kSkipBusyGpu,
  kSkipLate,
  kPreemptedByReal,
  kCancelPastGuard,
};

struct NativeSlotEvalInput {
  bool has_pending_real_frame = false;
  bool rollback_cancelled = false;
  bool prev_pred_fence_pending = false;
  bool real_fence_pending = false;
  int64_t now_ns = 0;
  int64_t real_swap_ns = 0;
  int64_t slot_target_ns = 0;
  int64_t slot_latest_ns = 0;
  int64_t est_pred_total_ns = 0;
  int64_t est_pred_cpu_ns = 0;
};

constexpr NativeSlotDecision DecidePredictedSlotAction(const NativeSlotEvalInput& in) noexcept {
  if (in.has_pending_real_frame || in.rollback_cancelled) {
    return NativeSlotDecision::kPreemptedByReal;
  }
  const int64_t est_total = (in.est_pred_total_ns > 0) ? in.est_pred_total_ns : 0;
  const int64_t est_cpu = (in.est_pred_cpu_ns > 0) ? in.est_pred_cpu_ns : 0;
  constexpr int64_t kUiGuardBudgetNs = kTickDurationNs - kNextTickGuardNs;
  constexpr int64_t kGpuGuardBudgetNs = kTickDurationNs - kSlotGpuGuardNs;
  if (est_cpu >= kUiGuardBudgetNs || est_total >= kGpuGuardBudgetNs) {
    return NativeSlotDecision::kCancelPastGuard;
  }
  const int64_t elapsed_ns = (in.now_ns >= in.real_swap_ns) ? (in.now_ns - in.real_swap_ns) : 0;
  // Latency Invariant #1: UI thread must finish recording >= kNextTickGuardNs (2.0 ms) before the
  // next 60 Hz guest swap, and GPU must finish >= kSlotGpuGuardNs (0.5 ms) before the next guest
  // swap (~2.0 ms before the next real frame reaches the GPU).
  if (elapsed_ns > (kUiGuardBudgetNs - est_cpu) || elapsed_ns > (kGpuGuardBudgetNs - est_total)) {
    return NativeSlotDecision::kCancelPastGuard;
  }
  if (in.now_ns < in.slot_target_ns) {
    return NativeSlotDecision::kWait;
  }
  if (in.prev_pred_fence_pending) {
    return NativeSlotDecision::kSkipBusyGpu;
  }
  if (in.now_ns > in.slot_latest_ns) {
    return NativeSlotDecision::kSkipLate;
  }
  if (in.real_fence_pending) {
    return NativeSlotDecision::kWait;
  }
  return NativeSlotDecision::kPresentNow;
}

constexpr float PredictedSlotFraction(uint32_t pass_idx,
                                      uint32_t extra_count,
                                      float override_t = 0.0f) noexcept {
  if (override_t > 0.0f) {
    return (override_t < 1.0f) ? override_t : 1.0f;
  }
  const uint32_t n = (extra_count == 0u) ? 1u : extra_count;
  const uint32_t idx = (pass_idx < n) ? pass_idx : (n - 1u);
  return static_cast<float>(idx + 1u) / static_cast<float>(n + 1u);
}

constexpr int64_t PredictedSlotTargetNs(int64_t anchor_ns,
                                        uint32_t pass_idx,
                                        uint32_t extra_count) noexcept {
  if consteval {
    const uint32_t n = (extra_count == 0u) ? 1u : extra_count;
    return anchor_ns + (1000000000LL * static_cast<int64_t>(pass_idx + 1u)) /
                           static_cast<int64_t>(60u * (n + 1u));
  } else {
    return rex::gpu::unlocked::SlotTarget(anchor_ns, pass_idx, extra_count,
                                          rex::gpu::unlocked::PaceLimits{1000000000LL});
  }
}

constexpr int64_t PredictedSlotLatestNs(int64_t anchor_ns,
                                        uint32_t pass_idx,
                                        uint32_t extra_count) noexcept {
  if consteval {
    const uint32_t n = (extra_count == 0u) ? 1u : extra_count;
    return anchor_ns + (1000000000LL * static_cast<int64_t>(2u * pass_idx + 3u)) /
                           static_cast<int64_t>(120u * (n + 1u));
  } else {
    return rex::gpu::unlocked::SlotLatest(anchor_ns, pass_idx, extra_count,
                                          rex::gpu::unlocked::PaceLimits{1000000000LL});
  }
}

}  // namespace doa4::native_render
