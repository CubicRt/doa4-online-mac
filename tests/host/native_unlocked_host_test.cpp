// Host test for src/render/doa4_native_unlocked.h (doa4_native >60 FPS policy, prediction
// extraction/patching, and stateful RT analysis).
// Built and run by run_native_unlocked_test.bat (POSIX-compatible with -DREX_UNLOCKED_HOST_TEST=1).

#include "render/doa4_native_unlocked.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                               \
  do {                                                            \
    ++g_checks;                                                   \
    if (!(cond)) {                                                \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      std::fflush(stdout);                                        \
      ++g_failures;                                               \
    }                                                             \
  } while (0)

using doa4::native_render::AnalyzeFrameStatefulRts;
using doa4::native_render::BuildNativeCaptureSlot;
using doa4::native_render::BuildNativePredictedPlan;
using doa4::native_render::ClearCmd;
using doa4::native_render::ComputeNativeTargetExtraPasses;
using doa4::native_render::ComputePredRegUsedMask;
using doa4::native_render::ComputePredRegUsedMaskFromStaticUsage;
using doa4::native_render::ComputePredRegUsedMaskFromUcode;
using doa4::native_render::DecidePredictedSlotAction;
using doa4::native_render::Draw2DCmd;
using doa4::native_render::Draw3DCmd;
using doa4::native_render::IsBoneMatrixExtrapolationSafe;
using doa4::native_render::kMaxNativeExtraPasses;
using doa4::native_render::kNativeCameraCutThreshold;
using doa4::native_render::kNativeDrawStepThreshold;
using doa4::native_render::kNextTickGuardMs;
using doa4::native_render::kNextTickGuardNs;
using doa4::native_render::kPredBoneRowsMask;
using doa4::native_render::kPredXenosRegIndices;
using doa4::native_render::kSlotGpuGuardNs;
using doa4::native_render::kSubmitStallFenceDiscardMs;
using doa4::native_render::kTickDurationNs;
using doa4::native_render::Native3DFrameData;
using doa4::native_render::NativeBudgetConfig;
using doa4::native_render::NativeBudgetGuard;
using doa4::native_render::NativeCaptureSlot;
using doa4::native_render::NativeCmdEntry;
using doa4::native_render::NativeCmdType;
using doa4::native_render::NativeFrameBundle;
using doa4::native_render::NativePredConstPatch;
using doa4::native_render::NativePredictedPlan;
using doa4::native_render::NativePresentMode;
using doa4::native_render::NativePrimTopology;
using doa4::native_render::NativeSlotDecision;
using doa4::native_render::NativeSlotEvalInput;
using doa4::native_render::NativeStatefulRtScan;
using doa4::native_render::PatchDrawConstantsForFraction;
using doa4::native_render::PredictedSlotFraction;
using doa4::native_render::PredictedSlotLatestNs;
using doa4::native_render::PredictedSlotTargetNs;
using doa4::native_render::ResolveCmd;
using doa4::native_render::SetRenderTargetCmd;
using doa4::native_render::ShouldObserveImmediateFenceWallMs;
using doa4::native_render::ShouldStandDownForNativeVsync;
using doa4::native_render::ShouldStandDownPredictionForWindowState;
using doa4::native_render::XenosConstSlotRange;
using doa4::native_render::ucode_detail::StaticConstUsage;
using rex::gpu::unlocked::CameraScratch;
using rex::gpu::unlocked::DrawConsts;
using rex::gpu::unlocked::kNoPartner;
using rex::gpu::unlocked::kPredRegCount;
using rex::gpu::unlocked::PaceLimits;
using rex::gpu::unlocked::PairScratch;
using rex::gpu::unlocked::Rate;
using rex::gpu::unlocked::SlotLatest;
using rex::gpu::unlocked::SlotTarget;
using rex::gpu::unlocked::StandDown;

void FillIdentityCam(float out[16], float tx) {
  std::memset(out, 0, 16u * sizeof(float));
  out[0] = 1.0f;
  out[5] = 1.0f;
  out[10] = 1.0f;
  out[15] = 1.0f;
  out[12] = tx;
}

void WriteMat4(std::vector<float>& pool, uint32_t offset, uint32_t start_reg, const float m[16]) {
  std::memcpy(&pool[static_cast<size_t>(offset) + static_cast<size_t>(start_reg) * 4u], m,
              16u * sizeof(float));
}

bool ApproxEq(float a, float b, float eps = 1e-5f) {
  return std::fabs(a - b) <= eps;
}

void TestVsyncStanddownAndTargetExtraPasses() {
  CHECK(kMaxNativeExtraPasses == 5u);
  CHECK(kNativeCameraCutThreshold == 3.0f);
  CHECK(kNativeDrawStepThreshold == 2.0f);
  CHECK(kPredXenosRegIndices[0] == 21u);
  CHECK(kPredXenosRegIndices[3] == 24u);
  CHECK(kPredXenosRegIndices[4] == 50u);
  CHECK(kPredXenosRegIndices[19] == 65u);
  CHECK(kPredXenosRegIndices[20] == 29u);
  CHECK(kPredXenosRegIndices[23] == 32u);
  CHECK(kPredXenosRegIndices[24] == 12u);
  CHECK(kPredXenosRegIndices[27] == 15u);

  CHECK(ShouldStandDownForNativeVsync(NativePresentMode::kVsync, 60.0f) == true);
  CHECK(ShouldStandDownForNativeVsync(NativePresentMode::kVsync, 89.9f) == true);
  CHECK(ShouldStandDownForNativeVsync(NativePresentMode::kVsync, 90.0f) == false);
  CHECK(ShouldStandDownForNativeVsync(NativePresentMode::kVsync, 120.0f) == false);
  CHECK(ShouldStandDownForNativeVsync(NativePresentMode::kImmediate, 60.0f) == false);
  CHECK(ShouldStandDownForNativeVsync(NativePresentMode::kMailbox, 60.0f) == false);

  CHECK(ComputeNativeTargetExtraPasses(Rate::k60, NativePresentMode::kImmediate, 240.0f) == 0u);
  CHECK(ComputeNativeTargetExtraPasses(Rate::k120, NativePresentMode::kImmediate, 60.0f) == 1u);
  CHECK(ComputeNativeTargetExtraPasses(Rate::k240, NativePresentMode::kImmediate, 60.0f) == 3u);
  CHECK(ComputeNativeTargetExtraPasses(Rate::kUnlocked, NativePresentMode::kImmediate, 60.0f) == 3u);
  CHECK(ComputeNativeTargetExtraPasses(Rate::kUnlocked, NativePresentMode::kImmediate, 240.0f) == 3u);
  CHECK(ComputeNativeTargetExtraPasses(Rate::kUnlocked, NativePresentMode::kImmediate, 300.0f) == 4u);
  CHECK(ComputeNativeTargetExtraPasses(Rate::kUnlocked, NativePresentMode::kImmediate, 360.0f) == 5u);
  CHECK(ComputeNativeTargetExtraPasses(Rate::kUnlocked, NativePresentMode::kImmediate, 500.0f) == 5u);

  // VSync-only high-Hz display clamping (including NTSC fractional 119.88 / 239.76 Hz).
  CHECK(ComputeNativeTargetExtraPasses(Rate::k240, NativePresentMode::kVsync, 120.0f) == 1u);
  CHECK(ComputeNativeTargetExtraPasses(Rate::k240, NativePresentMode::kVsync, 119.88f) == 1u);
  CHECK(ComputeNativeTargetExtraPasses(Rate::kUnlocked, NativePresentMode::kVsync, 119.88f) == 1u);
  CHECK(ComputeNativeTargetExtraPasses(Rate::kUnlocked, NativePresentMode::kVsync, 120.0f) == 1u);
  CHECK(ComputeNativeTargetExtraPasses(Rate::kUnlocked, NativePresentMode::kVsync, 144.0f) == 1u);
  CHECK(ComputeNativeTargetExtraPasses(Rate::kUnlocked, NativePresentMode::kVsync, 180.0f) == 2u);
  CHECK(ComputeNativeTargetExtraPasses(Rate::kUnlocked, NativePresentMode::kVsync, 239.76f) == 3u);
  CHECK(ComputeNativeTargetExtraPasses(Rate::k240, NativePresentMode::kVsync, 239.76f) == 3u);
  CHECK(ComputeNativeTargetExtraPasses(Rate::k240, NativePresentMode::kVsync, 60.0f) == 0u);
}

void TestComputePredRegUsedMask() {
  const XenosConstSlotRange ranges[] = {{12u, 4u}, {21u, 4u}, {50u, 8u}};
  const uint32_t compacted = ComputePredRegUsedMask(ranges, 0u);
  CHECK(compacted == ((0xFu << 24u) | 0xFu | (0xFFu << 4u)));
  CHECK((compacted & (0xFFFu << 12u)) == 0u);

  const uint32_t uncompacted = ComputePredRegUsedMask({}, 33u);
  CHECK(uncompacted == ((0xFu << 24u) | 0xFu | (0xFu << 20u)));
  CHECK((uncompacted & (0xFFFFu << 4u)) == 0u);
}

void TestPredictPlanAndSharedConstOffsetNoConflict() {
  constexpr uint32_t kVec4s = 70u;
  constexpr uint32_t kFloats = kVec4s * 4u;

  Native3DFrameData prev_d3d{};
  prev_d3d.const_pool.assign(kFloats, 0.0f);
  float cam_p[16]{};
  FillIdentityCam(cam_p, 10.0f);
  cam_p[0] = 1.0f;  // c21.x
  WriteMat4(prev_d3d.const_pool, 0u, 21u, cam_p);
  Draw3DCmd d_prev{};
  d_prev.vs_handle = 1u;
  d_prev.ps_handle = 2u;
  d_prev.topology = NativePrimTopology::kTriangleList;
  d_prev.is_indexed = true;
  d_prev.index_count = 36u;
  d_prev.vs_const_offset = 0u;
  d_prev.vs_const_count = kFloats;
  prev_d3d.draws_3d.push_back(d_prev);

  Native3DFrameData cur_d3d{};
  cur_d3d.const_pool.assign(kFloats, 0.0f);
  float cam_n[16]{};
  FillIdentityCam(cam_n, 10.0f);
  cam_n[0] = 3.0f;  // c21.x moved +2.0f from tick N-1
  WriteMat4(cur_d3d.const_pool, 0u, 21u, cam_n);
  const std::vector<float> orig_pool = cur_d3d.const_pool;

  // Two distinct draws share the exact same vs_const_offset = 0 in tick N's const_pool.
  Draw3DCmd d_cur0 = d_prev;
  Draw3DCmd d_cur1 = d_prev;
  d_cur1.index_count = 999u;  // Unpaired and uses c50-53 (not c21-24), so no camera fallback.
  cur_d3d.draws_3d.push_back(d_cur0);
  cur_d3d.draws_3d.push_back(d_cur1);

  auto lookup_prev = [](const Draw3DCmd& draw, uint64_t& vs, uint64_t& ps, uint32_t& used) {
    vs = draw.vs_handle;
    ps = draw.ps_handle;
    used = 0xFu;  // c21..c24
  };
  auto lookup_cur = [](const Draw3DCmd& draw, uint64_t& vs, uint64_t& ps, uint32_t& used) {
    vs = draw.vs_handle;
    ps = draw.ps_handle;
    used = (draw.index_count == 36u) ? 0xFu : (0xFu << 4u);  // draw 1 uses c50..c53 only
  };

  NativeCaptureSlot prev_slot{};
  NativeCaptureSlot cur_slot{};
  BuildNativeCaptureSlot(1u, prev_d3d, lookup_prev, prev_slot);
  BuildNativeCaptureSlot(2u, cur_d3d, lookup_cur, cur_slot);

  PairScratch pair_scratch{};
  CameraScratch cam_scratch{};
  std::vector<DrawConsts> view_cur;
  std::vector<DrawConsts> view_prev;
  std::vector<uint32_t> cur_partners;
  NativePredictedPlan plan{};
  BuildNativePredictedPlan(cur_slot, prev_slot, nullptr, {}, 1.0, pair_scratch, cam_scratch,
                           view_cur, view_prev, cur_partners, plan);

  CHECK(plan.status == StandDown::kNone);
  CHECK(plan.draws.size() == 2u);
  CHECK(plan.draws[0].partner == 0u);
  CHECK(plan.draws[0].rows == 0xFu);
  CHECK(!plan.draws[0].camera_fallback);
  CHECK(plan.draws[1].partner == kNoPartner);
  CHECK(plan.draws[1].rows == 0u);
  CHECK(!plan.draws[1].camera_fallback);
  CHECK(plan.paired_count == 1u);
  CHECK(plan.fallback_count == 0u);
  CHECK(plan.patched_draw_count == 1u);

  NativePredConstPatch patch{};
  PatchDrawConstantsForFraction(0.5f, cur_d3d, cur_slot, prev_slot, plan, patch);
  CHECK(patch.draw_override_offset.size() == 2u);
  CHECK(patch.draw_override_offset[0] != UINT32_MAX);
  CHECK(patch.draw_override_offset[1] == UINT32_MAX);
  const float patched_c21_x =
      patch.patched_const_pool[static_cast<size_t>(patch.draw_override_offset[0]) + 21u * 4u];
  CHECK(ApproxEq(patched_c21_x, 3.0f + 0.5f * 2.0f));
  CHECK(cur_d3d.const_pool == orig_pool);
}

void TestCameraCutDrawStepDampAndFallback() {
  constexpr uint32_t kVec4s = 70u;
  constexpr uint32_t kFloats = kVec4s * 4u;

  auto make_draw = [](uint32_t vs, uint32_t index_count, uint32_t const_off) {
    Draw3DCmd d{};
    d.vs_handle = vs;
    d.ps_handle = 1u;
    d.topology = NativePrimTopology::kTriangleList;
    d.is_indexed = true;
    d.index_count = index_count;
    d.vs_const_offset = const_off;
    d.vs_const_count = kFloats;
    return d;
  };
  auto meta_cam = [](const Draw3DCmd& draw, uint64_t& vs, uint64_t& ps, uint32_t& used) {
    vs = draw.vs_handle;
    ps = draw.ps_handle;
    used = (draw.vs_handle == 10u) ? 0xFu : (0xFu | (0xFu << 4u));
  };

  // 1) Camera cut: step 3.5f > 3.0f -> StandDown::kCut.
  {
    Native3DFrameData p_d3d{}, c_d3d{};
    p_d3d.const_pool.assign(kFloats, 0.0f);
    c_d3d.const_pool.assign(kFloats, 0.0f);
    float cp[16]{}, cn[16]{};
    FillIdentityCam(cp, 0.0f);
    FillIdentityCam(cn, 3.5f);
    WriteMat4(p_d3d.const_pool, 0u, 21u, cp);
    WriteMat4(c_d3d.const_pool, 0u, 21u, cn);
    p_d3d.draws_3d.push_back(make_draw(10u, 12u, 0u));
    c_d3d.draws_3d.push_back(make_draw(10u, 12u, 0u));

    NativeCaptureSlot p_slot{}, c_slot{};
    BuildNativeCaptureSlot(1u, p_d3d, meta_cam, p_slot);
    BuildNativeCaptureSlot(2u, c_d3d, meta_cam, c_slot);
    PairScratch ps{};
    CameraScratch cs{};
    std::vector<DrawConsts> vc, vp;
    std::vector<uint32_t> partners;
    NativePredictedPlan plan{};
    BuildNativePredictedPlan(c_slot, p_slot, nullptr, {}, 0.5, ps, cs, vc, vp, partners, plan);
    CHECK(plan.status == StandDown::kCut);
  }

  // 2) Draw step > 2.0f zeroes rows for that draw while keeping other draws predicted;
  //    reversing motion across N-2, N-1, N with damp = 0.5 scales delta by 0.5;
  //    unpaired draw carrying cam_n in c21..c24 gets camera_fallback == true.
  {
    Native3DFrameData p2_d3d{}, p_d3d{}, c_d3d{};
    p2_d3d.const_pool.assign(kFloats * 3u, 0.0f);
    p_d3d.const_pool.assign(kFloats * 3u, 0.0f);
    c_d3d.const_pool.assign(kFloats * 4u, 0.0f);

    float cam_p2[16]{}, cam_p[16]{}, cam_n[16]{};
    FillIdentityCam(cam_p2, 0.0f);
    FillIdentityCam(cam_p, 1.0f);
    FillIdentityCam(cam_n, 2.0f);

    // Draw 0: camera-carrying reversing bone (p2: 0, p: +1.0, n: 0.0 => dot < 0 => damp 0.5).
    // Draw 1: camera-carrying draw whose bone jumps 2.5f -> 0.0f (relative DrawStep = 2.5f > 2.0f) => rows == 0.
    // Draw 2: steady camera anchor (so cam_n is the majority camera).
    // Draw 3 (cur only): unpaired draw carrying cam_n in c21..c24 => camera_fallback == true.
    float b_p2[16]{}, b_p[16]{}, b_n[16]{}, b_jump_p[16]{}, b_jump_n[16]{};
    FillIdentityCam(b_p2, 0.0f);
    FillIdentityCam(b_p, 1.0f);
    FillIdentityCam(b_n, 0.0f);
    FillIdentityCam(b_jump_p, 2.5f);
    FillIdentityCam(b_jump_n, 0.0f);

    WriteMat4(p2_d3d.const_pool, 0u, 21u, cam_p2);
    WriteMat4(p2_d3d.const_pool, 0u, 50u, b_p2);
    WriteMat4(p2_d3d.const_pool, kFloats, 21u, cam_p2);
    WriteMat4(p2_d3d.const_pool, kFloats, 50u, b_jump_p);
    WriteMat4(p2_d3d.const_pool, kFloats * 2u, 21u, cam_p2);

    WriteMat4(p_d3d.const_pool, 0u, 21u, cam_p);
    WriteMat4(p_d3d.const_pool, 0u, 50u, b_p);
    WriteMat4(p_d3d.const_pool, kFloats, 21u, cam_p);
    WriteMat4(p_d3d.const_pool, kFloats, 50u, b_jump_p);
    WriteMat4(p_d3d.const_pool, kFloats * 2u, 21u, cam_p);

    WriteMat4(c_d3d.const_pool, 0u, 21u, cam_n);
    WriteMat4(c_d3d.const_pool, 0u, 50u, b_n);
    WriteMat4(c_d3d.const_pool, kFloats, 21u, cam_n);
    WriteMat4(c_d3d.const_pool, kFloats, 50u, b_jump_n);
    WriteMat4(c_d3d.const_pool, kFloats * 2u, 21u, cam_n);
    WriteMat4(c_d3d.const_pool, kFloats * 3u, 21u, cam_n);

    p2_d3d.draws_3d = {make_draw(20u, 10u, 0u), make_draw(21u, 20u, kFloats),
                       make_draw(10u, 30u, kFloats * 2u)};
    p_d3d.draws_3d = {make_draw(20u, 10u, 0u), make_draw(21u, 20u, kFloats),
                      make_draw(10u, 30u, kFloats * 2u)};
    c_d3d.draws_3d = {make_draw(20u, 10u, 0u), make_draw(21u, 20u, kFloats),
                      make_draw(10u, 30u, kFloats * 2u), make_draw(10u, 99u, kFloats * 3u)};

    NativeCaptureSlot p2_slot{}, p_slot{}, c_slot{};
    BuildNativeCaptureSlot(1u, p2_d3d, meta_cam, p2_slot);
    BuildNativeCaptureSlot(2u, p_d3d, meta_cam, p_slot);
    BuildNativeCaptureSlot(3u, c_d3d, meta_cam, c_slot);

    PairScratch ps{};
    CameraScratch cs{};
    std::vector<DrawConsts> vc, vp;
    std::vector<uint32_t> prev_partners = {0u, 1u, 2u};
    std::vector<uint32_t> cur_partners;
    NativePredictedPlan plan{};
    BuildNativePredictedPlan(c_slot, p_slot, &p2_slot, prev_partners, 0.5, ps, cs, vc, vp,
                             cur_partners, plan);

    CHECK(plan.status == StandDown::kNone);
    CHECK(plan.draws.size() == 4u);
    CHECK(plan.draws[0].rows == (0xFu | (0xFu << 4u)));
    CHECK(ApproxEq(plan.draws[0].group_damp[1], 0.5f));
    CHECK(ApproxEq(plan.draws[0].group_damp[0], 1.0f));
    CHECK(plan.draws[1].rows == 0u);  // jumped 2.5f > 2.0f
    CHECK(plan.draws[2].rows == 0xFu);
    CHECK(plan.draws[3].camera_fallback == true);
    CHECK(plan.draws[3].rows == 0xFu);
    CHECK(plan.paired_count == 2u);
    CHECK(plan.fallback_count == 1u);
    CHECK(plan.patched_draw_count == 3u);

    NativePredConstPatch patch{};
    PatchDrawConstantsForFraction(0.5f, c_d3d, c_slot, p_slot, plan, patch);
    CHECK(patch.draw_override_offset[0] != UINT32_MAX);
    CHECK(patch.draw_override_offset[1] == UINT32_MAX);
    CHECK(patch.draw_override_offset[2] != UINT32_MAX);
    CHECK(patch.draw_override_offset[3] != UINT32_MAX);

    // Draw 0 bone 0 (c53.x = offset 53*4 + 0): n=0, p=1, delta=-1, damp=0.5, t=0.5 -> -0.25.
    const float d0_bone_tx =
        patch.patched_const_pool[static_cast<size_t>(patch.draw_override_offset[0]) + 53u * 4u];
    CHECK(ApproxEq(d0_bone_tx, 0.0f + (0.5f * 0.5f) * (0.0f - 1.0f)));
    // Draw 3 camera fallback (c24.x = offset 24*4 + 0): cam_n=2, cam_p=1, t=0.5 -> 2.5.
    const float d3_cam_tx =
        patch.patched_const_pool[static_cast<size_t>(patch.draw_override_offset[3]) + 24u * 4u];
    CHECK(ApproxEq(d3_cam_tx, 2.0f + 0.5f * (2.0f - 1.0f)));
  }

  // 3) Mismatched `used` masks within a group across N-2, N-1, N must not cause bogus reversal
  //    damping from inactive registers that were non-zero in one tick and zeroed in another.
  //    Here cn == pn == 1 so PairByConstants pairs by occurrence even though `used` differs:
  //    - active c50.x moves steadily +0.5 -> +1.0 -> +1.5 (non-reversing, dot > 0)
  //    - inactive c51.x is used ONLY in tick N-1 with value 10.0f (0 in N-2 and N), which would
  //      contribute (0 - 10) * (10 - 0) = -100 to a naive 16-float group dot product!
  {
    Native3DFrameData p2_d3d{}, p_d3d{}, c_d3d{};
    p2_d3d.const_pool.assign(kFloats, 0.0f);
    p_d3d.const_pool.assign(kFloats, 0.0f);
    c_d3d.const_pool.assign(kFloats, 0.0f);

    float cam[16]{};
    FillIdentityCam(cam, 0.0f);
    WriteMat4(p2_d3d.const_pool, 0u, 21u, cam);
    WriteMat4(p_d3d.const_pool, 0u, 21u, cam);
    WriteMat4(c_d3d.const_pool, 0u, 21u, cam);

    p2_d3d.const_pool[50u * 4u] = 0.5f;
    p_d3d.const_pool[50u * 4u] = 1.0f;
    c_d3d.const_pool[50u * 4u] = 1.5f;
    p_d3d.const_pool[51u * 4u] = 10.0f;  // Only marked used in prev (tick N-1).

    p2_d3d.draws_3d.push_back(make_draw(30u, 12u, 0u));
    p_d3d.draws_3d.push_back(make_draw(30u, 12u, 0u));
    c_d3d.draws_3d.push_back(make_draw(30u, 12u, 0u));

    auto meta_c50_only = [](const Draw3DCmd& draw, uint64_t& vs, uint64_t& ps, uint32_t& used) {
      vs = draw.vs_handle;
      ps = draw.ps_handle;
      used = 0xFu | (1u << 4u);  // c21..c24 + c50 only
    };
    auto meta_c50_c51 = [](const Draw3DCmd& draw, uint64_t& vs, uint64_t& ps, uint32_t& used) {
      vs = draw.vs_handle;
      ps = draw.ps_handle;
      used = 0xFu | (3u << 4u);  // c21..c24 + c50 + c51
    };

    NativeCaptureSlot p2_slot{}, p_slot{}, c_slot{};
    BuildNativeCaptureSlot(1u, p2_d3d, meta_c50_only, p2_slot);
    BuildNativeCaptureSlot(2u, p_d3d, meta_c50_c51, p_slot);
    BuildNativeCaptureSlot(3u, c_d3d, meta_c50_only, c_slot);

    PairScratch ps{};
    CameraScratch cs{};
    std::vector<DrawConsts> vc, vp;
    std::vector<uint32_t> prev_partners = {0u};
    std::vector<uint32_t> cur_partners;
    NativePredictedPlan plan{};
    BuildNativePredictedPlan(c_slot, p_slot, &p2_slot, prev_partners, 0.25, ps, cs, vc, vp,
                             cur_partners, plan);

    CHECK(plan.status == StandDown::kNone);
    CHECK(plan.draws.size() == 1u);
    CHECK(plan.draws[0].rows == (0xFu | (1u << 4u)));
    CHECK(ApproxEq(plan.draws[0].group_damp[1], 1.0f));

    NativePredConstPatch patch{};
    PatchDrawConstantsForFraction(0.5f, c_d3d, c_slot, p_slot, plan, patch);
    CHECK(patch.draw_override_offset[0] != UINT32_MAX);
    const float pred_c50_x =
        patch.patched_const_pool[static_cast<size_t>(patch.draw_override_offset[0]) + 50u * 4u];
    CHECK(ApproxEq(pred_c50_x, 1.5f + 0.5f * (1.5f - 1.0f)));
  }
}

void TestAnalyzeFrameStatefulRts() {
  // 1) Full-dest resolve of 0x1000 followed by sampling 0x1000 -> NOT protected.
  // 2) Sampling 0x2000 before full-dest resolve of 0x2000 -> protected, NOT partial.
  // 3) Partial resolve into 0x3000 -> protected AND partial.
  // 4) Reading depth alias 0x4000 before resolving depth 0x4000 -> depth protected.
  {
    NativeFrameBundle b{};
    NativeStatefulRtScan scan{};

    ResolveCmd r1{};
    r1.dest_tex_addr = 0x1000u;
    r1.dest_w = 1280u;
    r1.dest_h = 720u;
    b.cmds.resolves.push_back(r1);
    b.cmds.order.push_back(NativeCmdEntry{NativeCmdType::kResolve, 0u});

    Draw3DCmd d0{};
    d0.ps_textures[0].rt_alias = 0x1000u;  // after full resolve
    d0.ps_textures[1].rt_alias = 0x2000u;  // before full resolve
    d0.ps_textures[2].rt_alias = 0x4000u;  // depth read before resolve
    d0.ps_textures[2].is_depth_alias = true;
    b.d3d.draws_3d.push_back(d0);
    b.cmds.order.push_back(NativeCmdEntry{NativeCmdType::kDraw3D, 0u});

    ResolveCmd r2{};
    r2.dest_tex_addr = 0x2000u;
    r2.dest_w = 1280u;
    r2.dest_h = 720u;
    b.cmds.resolves.push_back(r2);
    b.cmds.order.push_back(NativeCmdEntry{NativeCmdType::kResolve, 1u});

    ResolveCmd r3{};
    r3.dest_tex_addr = 0x3000u;
    r3.dest_w = 1280u;
    r3.dest_h = 720u;
    r3.has_src_rect = true;
    r3.src_rect[0] = 0;
    r3.src_rect[1] = 0;
    r3.src_rect[2] = 640;
    r3.src_rect[3] = 360;
    r3.has_dest_point = true;
    r3.dest_point[0] = 64;
    r3.dest_point[1] = 32;
    b.cmds.resolves.push_back(r3);
    b.cmds.order.push_back(NativeCmdEntry{NativeCmdType::kResolve, 2u});

    ResolveCmd r4{};
    r4.dest_tex_addr = 0x4000u;
    r4.dest_w = 1280u;
    r4.dest_h = 720u;
    r4.is_depth = true;
    b.cmds.resolves.push_back(r4);
    b.cmds.order.push_back(NativeCmdEntry{NativeCmdType::kResolve, 3u});

    AnalyzeFrameStatefulRts(b, scan);
    CHECK(!scan.IsColorAliasProtected(0x1000u));
    CHECK(scan.IsColorAliasProtected(0x2000u));
    CHECK(!scan.IsColorAliasPartial(0x2000u));
    CHECK(scan.IsColorAliasProtected(0x3000u));
    CHECK(scan.IsColorAliasPartial(0x3000u));
    CHECK(scan.IsDepthAliasProtected(0x4000u));
    CHECK(!scan.IsDepthAliasPartial(0x4000u));
    CHECK(!scan.has_persistent_offscreen_load);
  }

  // 5a) Offscreen RT 0x5000 drawn before any clear -> protected_offscreen_rts contains 0x5000.
  {
    NativeFrameBundle b{};
    NativeStatefulRtScan scan{};
    SetRenderTargetCmd rt{};
    rt.rt_guest_addr = 0x5000u;
    rt.is_main_rt = false;
    rt.has_color_target = true;
    b.cmds.set_rts.push_back(rt);
    b.cmds.order.push_back(NativeCmdEntry{NativeCmdType::kSetRt, 0u});
    b.cmds.draws.push_back(Draw2DCmd{});
    b.cmds.order.push_back(NativeCmdEntry{NativeCmdType::kDraw2D, 0u});
    AnalyzeFrameStatefulRts(b, scan);
    CHECK(scan.has_persistent_offscreen_load == true);
    CHECK(scan.IsOffscreenRtProtected(0x5000u) == true);
    CHECK(scan.protected_offscreen_rts.size() == 1u);
  }

  // 5b) Offscreen RT 0x5000 cleared before drawing -> NOT protected.
  {
    NativeFrameBundle b{};
    NativeStatefulRtScan scan{};
    SetRenderTargetCmd rt{};
    rt.rt_guest_addr = 0x5000u;
    rt.is_main_rt = false;
    rt.has_color_target = true;
    b.cmds.set_rts.push_back(rt);
    b.cmds.order.push_back(NativeCmdEntry{NativeCmdType::kSetRt, 0u});
    ClearCmd clr{};
    clr.flags = 0x0Fu;
    b.cmds.clears.push_back(clr);
    b.cmds.order.push_back(NativeCmdEntry{NativeCmdType::kClear, 0u});
    Draw3DCmd d3{};
    d3.ps_handle = 0x1111u;
    b.d3d.draws_3d.push_back(d3);
    b.cmds.order.push_back(NativeCmdEntry{NativeCmdType::kDraw3D, 0u});
    AnalyzeFrameStatefulRts(b, scan);
    CHECK(scan.has_persistent_offscreen_load == false);
    CHECK(scan.IsOffscreenRtProtected(0x5000u) == false);
  }

  // 5c) Depth-only 3D draw (ps_handle == 0) or color-masked draw (write_mask == 0) or
  // cull_mode == 3 on offscreen RT does NOT flag the offscreen color RT as protected;
  // partial-rect color clear or color-writing 3D draw DOES protect it.
  {
    NativeFrameBundle b{};
    NativeStatefulRtScan scan{};
    SetRenderTargetCmd rt{};
    rt.rt_guest_addr = 0x6000u;
    rt.is_main_rt = false;
    rt.has_color_target = true;
    b.cmds.set_rts.push_back(rt);
    b.cmds.order.push_back(NativeCmdEntry{NativeCmdType::kSetRt, 0u});

    Draw3DCmd depth_only{};
    depth_only.ps_handle = 0u;
    b.d3d.draws_3d.push_back(depth_only);
    b.cmds.order.push_back(NativeCmdEntry{NativeCmdType::kDraw3D, 0u});

    Draw3DCmd masked{};
    masked.ps_handle = 0x2222u;
    masked.blend_key.write_mask = 0u;
    b.d3d.draws_3d.push_back(masked);
    b.cmds.order.push_back(NativeCmdEntry{NativeCmdType::kDraw3D, 1u});

    Draw3DCmd culled{};
    culled.ps_handle = 0x2222u;
    culled.raster_key.cull_mode = 3u;
    b.d3d.draws_3d.push_back(culled);
    b.cmds.order.push_back(NativeCmdEntry{NativeCmdType::kDraw3D, 2u});

    AnalyzeFrameStatefulRts(b, scan);
    CHECK(scan.has_persistent_offscreen_load == false);
    CHECK(scan.IsOffscreenRtProtected(0x6000u) == false);

    // Partial-rect color clear without prior full clear protects 0x6000.
    ClearCmd partial_clr{};
    partial_clr.flags = 0x0Fu;
    partial_clr.has_rect = true;
    b.cmds.clears.push_back(partial_clr);
    b.cmds.order.push_back(NativeCmdEntry{NativeCmdType::kClear, 0u});
    AnalyzeFrameStatefulRts(b, scan);
    CHECK(scan.has_persistent_offscreen_load == true);
    CHECK(scan.IsOffscreenRtProtected(0x6000u) == true);
  }

  // 8) Resolve with color clear_flags on an un-cleared offscreen RT must protect that RT before
  //    marking it cleared so prediction does not clear/overwrite the real offscreen RT.
  {
    NativeFrameBundle br;
    NativeStatefulRtScan scan;
    SetRenderTargetCmd rt_r{};
    rt_r.is_main_rt = false;
    rt_r.has_color_target = true;
    rt_r.rt_guest_addr = 0x7000u;
    br.cmds.set_rts.push_back(rt_r);
    br.cmds.order.push_back(NativeCmdEntry{NativeCmdType::kSetRt, 0u});
    ResolveCmd res_clr{};
    res_clr.dest_tex_addr = 0x7100u;
    res_clr.dest_w = 256u;
    res_clr.dest_h = 256u;
    res_clr.clear_flags = 1u;  // kClearColorMask
    br.cmds.resolves.push_back(res_clr);
    br.cmds.order.push_back(NativeCmdEntry{NativeCmdType::kResolve, 0u});
    Draw2DCmd d_after{};
    d_after.blend_key.write_mask = 0xFu;
    br.cmds.draws.push_back(d_after);
    br.cmds.order.push_back(NativeCmdEntry{NativeCmdType::kDraw2D, 0u});
    AnalyzeFrameStatefulRts(br, scan);
    CHECK(scan.has_persistent_offscreen_load == true);
    CHECK(scan.IsOffscreenRtProtected(0x7000u) == true);
  }
}

void TestDecidePredictedSlotActionLatencyInvariants() {
  static_assert(kNextTickGuardMs == 2.0);
  static_assert(kNextTickGuardNs == 2000000LL);
  static_assert(kTickDurationNs == 16666667LL);
  static_assert(PredictedSlotTargetNs(1000LL, 0u, 1u) == 1000LL + 8333333LL);
  static_assert(PredictedSlotLatestNs(1000LL, 0u, 1u) == 1000LL + 12500000LL);
  static_assert(DecidePredictedSlotAction(NativeSlotEvalInput{
                    .now_ns = 8333333LL,
                    .real_swap_ns = 0LL,
                    .slot_target_ns = 8333333LL,
                    .slot_latest_ns = 12500000LL,
                    .est_pred_total_ns = 1500000LL,
                }) == NativeSlotDecision::kPresentNow);

  CHECK(ApproxEq(PredictedSlotFraction(0u, 1u), 0.5f));
  CHECK(ApproxEq(PredictedSlotFraction(0u, 0u), 0.5f));
  CHECK(ApproxEq(PredictedSlotFraction(0u, 3u), 0.25f));
  CHECK(ApproxEq(PredictedSlotFraction(1u, 3u), 0.5f));
  CHECK(ApproxEq(PredictedSlotFraction(2u, 3u), 0.75f));
  CHECK(ApproxEq(PredictedSlotFraction(0u, 5u), 1.0f / 6.0f));
  CHECK(ApproxEq(PredictedSlotFraction(4u, 5u), 5.0f / 6.0f));
  CHECK(ApproxEq(PredictedSlotFraction(0u, 3u, 0.42f), 0.42f));
  CHECK(ApproxEq(PredictedSlotFraction(0u, 3u, 1.5f), 1.0f));
  CHECK(ApproxEq(PredictedSlotFraction(0u, 3u, std::numeric_limits<float>::infinity()), 1.0f));

  const PaceLimits ns_limits{1000000000LL};
  const int64_t anchor = 123456789LL;
  for (uint32_t extra = 1u; extra <= kMaxNativeExtraPasses; ++extra) {
    for (uint32_t idx = 0u; idx < extra; ++idx) {
      CHECK(PredictedSlotTargetNs(anchor, idx, extra) == SlotTarget(anchor, idx, extra, ns_limits));
      CHECK(PredictedSlotLatestNs(anchor, idx, extra) == SlotLatest(anchor, idx, extra, ns_limits));
    }
  }
  CHECK(PredictedSlotTargetNs(anchor, 0u, 0u) == SlotTarget(anchor, 0u, 0u, ns_limits));
  CHECK(PredictedSlotLatestNs(anchor, 0u, 0u) == SlotLatest(anchor, 0u, 0u, ns_limits));

  const int64_t swap_ns = 1000000000LL;
  const int64_t target_ns = PredictedSlotTargetNs(swap_ns, 0u, 1u);
  const int64_t latest_ns = PredictedSlotLatestNs(swap_ns, 0u, 1u);
  auto base_in = [&]() {
    NativeSlotEvalInput in{};
    in.now_ns = target_ns;
    in.real_swap_ns = swap_ns;
    in.slot_target_ns = target_ns;
    in.slot_latest_ns = latest_ns;
    in.est_pred_total_ns = 1500000LL;
    return in;
  };

  // Real frame pending always preempts even at exact target with ready fences.
  {
    NativeSlotEvalInput in = base_in();
    in.has_pending_real_frame = true;
    CHECK(DecidePredictedSlotAction(in) == NativeSlotDecision::kPreemptedByReal);
  }
  // Rollback cancellation always preempts.
  {
    NativeSlotEvalInput in = base_in();
    in.rollback_cancelled = true;
    CHECK(DecidePredictedSlotAction(in) == NativeSlotDecision::kPreemptedByReal);
  }
  // Pre-tick guard boundaries:
  // (a) GPU finish guard: exact fit at kTickDurationNs - kSlotGpuGuardNs - est_total passes, +1 ns cancels.
  {
    NativeSlotEvalInput in = base_in();
    in.est_pred_total_ns = 3000000LL;
    in.est_pred_cpu_ns = 1000000LL;
    in.now_ns = swap_ns + kTickDurationNs - kSlotGpuGuardNs - in.est_pred_total_ns;
    in.slot_latest_ns = in.now_ns + 1000000LL;
    CHECK(DecidePredictedSlotAction(in) == NativeSlotDecision::kPresentNow);
    in.now_ns += 1LL;
    CHECK(DecidePredictedSlotAction(in) == NativeSlotDecision::kCancelPastGuard);
  }
  // (b) UI-thread idle guard: exact fit at kTickDurationNs - kNextTickGuardNs - est_cpu passes, +1 ns cancels.
  {
    NativeSlotEvalInput in = base_in();
    in.est_pred_total_ns = 1500000LL;
    in.est_pred_cpu_ns = 1200000LL;
    in.now_ns = swap_ns + kTickDurationNs - kNextTickGuardNs - in.est_pred_cpu_ns;
    in.slot_latest_ns = in.now_ns + 1000000LL;
    CHECK(DecidePredictedSlotAction(in) == NativeSlotDecision::kPresentNow);
    in.now_ns += 1LL;
    CHECK(DecidePredictedSlotAction(in) == NativeSlotDecision::kCancelPastGuard);
  }
  // (c) 240 FPS Slot 2 (+12.50 ms) with realistic dGPU cost (0.94 ms CPU, 2.66 ms total) passes cleanly.
  {
    NativeSlotEvalInput in{};
    in.real_swap_ns = swap_ns;
    in.slot_target_ns = PredictedSlotTargetNs(swap_ns, 2u, 3u);
    in.slot_latest_ns = PredictedSlotLatestNs(swap_ns, 2u, 3u);
    in.now_ns = in.slot_target_ns;
    in.est_pred_cpu_ns = 940000LL;
    in.est_pred_total_ns = 2660000LL;
    CHECK(DecidePredictedSlotAction(in) == NativeSlotDecision::kPresentNow);
  }
  // Overflow-safe extreme estimates cancel instead of wrapping signed int64.
  {
    NativeSlotEvalInput in = base_in();
    in.est_pred_total_ns = std::numeric_limits<int64_t>::max();
    CHECK(DecidePredictedSlotAction(in) == NativeSlotDecision::kCancelPastGuard);
    in.est_pred_total_ns = 1000000LL;
    in.est_pred_cpu_ns = std::numeric_limits<int64_t>::max();
    CHECK(DecidePredictedSlotAction(in) == NativeSlotDecision::kCancelPastGuard);
  }
  // 1-deep fence gate: previous predicted fence still pending skips at/after slot_target_ns,
  // but an early wake before slot_target_ns still waits instead of falsely skipping.
  {
    NativeSlotEvalInput in = base_in();
    in.prev_pred_fence_pending = true;
    CHECK(DecidePredictedSlotAction(in) == NativeSlotDecision::kSkipBusyGpu);
    in.now_ns = target_ns - 1LL;
    CHECK(DecidePredictedSlotAction(in) == NativeSlotDecision::kWait);
  }
  // Before slot_target_ns -> wait.
  {
    NativeSlotEvalInput in = base_in();
    in.now_ns = target_ns - 1LL;
    CHECK(DecidePredictedSlotAction(in) == NativeSlotDecision::kWait);
  }
  // After slot_latest_ns -> skip late.
  {
    NativeSlotEvalInput in = base_in();
    in.now_ns = latest_ns + 1LL;
    CHECK(DecidePredictedSlotAction(in) == NativeSlotDecision::kSkipLate);
  }
  // Real fence pending inside [slot_target_ns, slot_latest_ns] -> wait (non-blocking retry).
  {
    NativeSlotEvalInput in = base_in();
    in.real_fence_pending = true;
    CHECK(DecidePredictedSlotAction(in) == NativeSlotDecision::kWait);
    in.now_ns = latest_ns;
    CHECK(DecidePredictedSlotAction(in) == NativeSlotDecision::kWait);
    in.now_ns = latest_ns + 1LL;
    CHECK(DecidePredictedSlotAction(in) == NativeSlotDecision::kSkipLate);
  }
  // All clear inside [slot_target_ns, slot_latest_ns] -> present now.
  {
    NativeSlotEvalInput in = base_in();
    CHECK(DecidePredictedSlotAction(in) == NativeSlotDecision::kPresentNow);
    in.now_ns = (target_ns + latest_ns) / 2LL;
    CHECK(DecidePredictedSlotAction(in) == NativeSlotDecision::kPresentNow);
    in.now_ns = latest_ns;
    CHECK(DecidePredictedSlotAction(in) == NativeSlotDecision::kPresentNow);
  }
}

void TestNativeBudgetGuardRampAndStepDown() {
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();

  // 1) Cold start returns 1 extra pass (never jumps straight to 3 or 5), ignores non-finite/negative inputs.
  {
    NativeBudgetGuard g;
    CHECK(g.max_extra_cap() == kMaxNativeExtraPasses);
    CHECK(g.AllowedExtraPasses(0u) == 0u);
    CHECK(g.AllowedExtraPasses(3u) == 1u);
    CHECK(g.AllowedExtraPasses(5u) == 1u);
    g.ObserveRealFrame(nan, -1.0);
    g.ObservePredFrame(inf, nan, 1u);
    g.NoteRealFrameAcquireStall(nan);
    g.NoteRealFrameAcquireStall(inf);
    CHECK(g.real_est_ms() == 0.0);
    CHECK(g.pred_est_ms() == 0.0);
    CHECK(g.pred_cpu_est_ms() == 0.0);
    CHECK(g.stall_bumps() == 0u);
    CHECK(g.AllowedExtraPasses(5u) == 1u);
  }

  // 2) Fast GPU ramps cleanly to 3 and 5 extra passes.
  {
    NativeBudgetGuard g;
    g.ObserveRealFrame(0.5, 1.0);  // total = 1.5 ms
    g.ObservePredFrame(0.4, 1.2, 1u);
    CHECK(std::fabs(g.real_est_ms() - 1.5) < 1e-6);
    CHECK(std::fabs(g.pred_est_ms() - 1.2) < 1e-6);
    CHECK(std::fabs(g.pred_cpu_est_ms() - 0.4) < 1e-6);
    CHECK(std::fabs(g.EstimatedPredTotalMs() - 1.6) < 1e-6);
    CHECK(g.AllowedExtraPasses(3u) == 3u);
    CHECK(g.AllowedExtraPasses(5u) == 5u);
  }

  // 3) Heavy iGPU stands down to 0, then recovers / periodic probe fires after probe_interval skips.
  {
    NativeBudgetGuard g;
    g.ObserveRealFrame(0.0, 9.0);
    g.ObservePredFrame(0.0, 6.0, 1u);
    CHECK(g.AllowedExtraPasses(3u) == 0u);
    // Drop real to 4.0 ms; should leave headroom to run again.
    for (int i = 0; i < 40; ++i) {
      g.ObserveRealFrame(0.0, 4.0);
    }
    CHECK(g.AllowedExtraPasses(3u) >= 1u);

    // Slot-0 guard alignment: a transient 9.5 ms pred_est_ms_ with fast real_est_ms_ (3.0 ms)
    // must NOT schedule a 1-pass tick that DecidePredictedSlotAction would deterministically
    // cancel as kCancelPastGuard (8.33 + 9.5 > 16.17). Once probe_interval skips elapse, the
    // recovery probe fires and NoteSubmittedExtra resets stale pred_est_ms_ so the probe can run.
    NativeBudgetGuard gp;
    NativeBudgetConfig cfg{};
    cfg.probe_interval = 60u;
    gp = NativeBudgetGuard(cfg);
    gp.ObserveRealFrame(0.0, 3.0);
    gp.ObservePredFrame(0.0, 16.0, 1u);  // 16.0 * 0.99^60 = 8.755 > slot0_fit_ms (7.833)
    for (uint32_t i = 0u; i < 60u; ++i) {
      CHECK(gp.AllowedExtraPasses(3u) == 0u);
      gp.NoteSkipped();
    }
    CHECK(gp.skips() == 60u);
    CHECK(gp.AllowedExtraPasses(3u) == 1u);
    gp.NoteSubmittedExtra(1u);
    CHECK(gp.EstimatedPredTotalMs() <= 3.0);
    // Cold scratch-RT frame exclusion: negative pred_cpu_ms skips CPU EWMA while still observing GPU.
    NativeBudgetGuard gc;
    gc.ObserveRealFrame(1.0, 0.5);
    gc.ObservePredFrame(-1.0, 0.6, 1u);
    CHECK(std::fabs(gc.pred_est_ms() - 0.6) < 1e-6);
    CHECK(gc.pred_cpu_est_ms() == 0.0);
    gc.ObservePredFrame(1.2, 0.5, 3u);
    CHECK(std::fabs(gc.pred_cpu_est_ms() - 1.2) < 1e-6);

    // Transient CPU spike (> slot0_fit_ms) must decay via NoteSkipped and reset on recovery probe.
    NativeBudgetGuard gcpu(cfg);
    gcpu.ObserveRealFrame(1.0, 1.0);
    gcpu.ObservePredFrame(16.0, 0.8, 1u);
    const double cpu_before = gcpu.pred_cpu_est_ms();
    for (uint32_t i = 0u; i < 60u; ++i) {
      CHECK(gcpu.AllowedExtraPasses(3u) == 0u);
      gcpu.NoteSkipped();
    }
    CHECK(gcpu.pred_cpu_est_ms() < cpu_before);
    CHECK(gcpu.AllowedExtraPasses(3u) == 1u);
    gcpu.NoteSubmittedExtra(1u);
    CHECK(gcpu.pred_cpu_est_ms() <= 1.5);
    CHECK(gcpu.EstimatedPredTotalMs() <= 3.5);

    // Multi-pass final-slot guard alignment: real=0.5, pred=4.0 fits avail_multi/4.0 = 3,
    // but 240 FPS Slot 2 remaining window is 16.667/4 - 0.5 = 3.667 < 4.0, so must clamp to 2.
    NativeBudgetGuard gm;
    gm.ObserveRealFrame(0.2, 0.3);
    gm.ObservePredFrame(1.0, 3.0, 1u);
    CHECK(gm.AllowedExtraPasses(3u) == 2u);

    // Final-slot UI-CPU guard alignment (next_tick_guard_ms = 2.0 ms):
    // (a) 360 FPS Slot 4 remaining UI budget is 16.667/6 - 2.0 = 0.778 ms; pred_cpu=1.0 ms
    //     clamps 5 -> 4 (Slot 3 UI budget = 16.667/5 - 2.0 = 1.333 ms >= 1.0 ms).
    NativeBudgetGuard g360;
    g360.ObserveRealFrame(0.3, 0.5);
    g360.ObservePredFrame(1.0, 0.5, 1u);
    CHECK(g360.AllowedExtraPasses(5u) == 4u);
    // (b) 240 FPS Slot 2 remaining UI budget is 16.667/4 - 2.0 = 2.167 ms; pred_cpu=2.3 ms
    //     clamps 3 -> 2 (Slot 1 UI budget = 16.667/3 - 2.0 = 3.556 ms >= 2.3 ms).
    NativeBudgetGuard g240;
    g240.ObserveRealFrame(0.2, 0.3);
    g240.ObservePredFrame(2.3, 0.5, 1u);
    CHECK(g240.AllowedExtraPasses(3u) == 2u);
    // (c) 1-pass Slot 0 remaining UI budget is 8.333 - 2.0 = 6.333 ms; pred_cpu=6.5 ms returns 0
    //     even though total pred_cost=7.0 ms <= slot0_fit_ms (7.833 ms).
    NativeBudgetGuard g120;
    g120.ObserveRealFrame(0.2, 0.3);
    g120.ObservePredFrame(6.5, 0.5, 1u);
    CHECK(g120.AllowedExtraPasses(1u) == 0u);
  }

  // 4) Sustained misses in 16-tick window step down 5->4->3->2->1, plus single-pass late cooldown.
  {
    NativeBudgetGuard g;
    g.ObserveRealFrame(0.4, 1.1);
    g.ObservePredFrame(0.4, 1.2, 1u);
    for (uint32_t expected_cap = 4u; expected_cap >= 1u; --expected_cap) {
      const uint32_t submitted = expected_cap + 1u;
      bool stepped = false;
      for (int i = 0; i < 16; ++i) {
        g.NoteTickPacing(submitted, 0u, submitted, 0u);
        if (g.max_extra_cap() == expected_cap) {
          stepped = true;
          break;
        }
      }
      CHECK(stepped);
      CHECK(g.max_extra_cap() == expected_cap);
    }
    CHECK(g.late_bumps() == 4u);

    // Inclusive vs disjoint gpu_busy_skips check: 16 ticks of (extra=3, presented=2, late=1, busy=1)
    // means only 1 unpresented per tick (1/3), hitting step-down cleanly on tick 16, not prematurely.
    NativeBudgetGuard gb;
    gb.ObserveRealFrame(0.4, 1.1);
    gb.ObservePredFrame(0.4, 1.2, 1u);
    for (int i = 0; i < 15; ++i) {
      gb.NoteTickPacing(3u, 2u, 1u, 1u);
    }
    CHECK(gb.max_extra_cap() == 5u);
    gb.NoteTickPacing(3u, 2u, 1u, 1u);
    CHECK(gb.max_extra_cap() == 2u);

    // Single-pass late streak: 1 late tick tolerated, 2nd triggers cooldown=30, next late doubles to 60.
    NativeBudgetGuard gl;
    gl.NoteTickPacing(1u, 0u, 1u, 0u);
    CHECK(gl.cooldown() == 0u);
    gl.NoteTickPacing(1u, 0u, 1u, 0u);
    CHECK(gl.cooldown() == 30u);
    CHECK(gl.late_bumps() == 1u);
    CHECK(gl.AllowedExtraPasses(1u) == 0u);
    while (gl.cooldown() > 0u) {
      gl.NoteSkipped();
    }
    gl.NoteTickPacing(1u, 0u, 1u, 0u);
    CHECK(gl.cooldown() == 60u);
    CHECK(gl.late_bumps() == 2u);
  }

  // 5) NoteRealFrameAcquireStall steps down 5->4->3->2->1 with exponential backoff, cooldown at cap 1.
  {
    NativeBudgetGuard g;
    g.ObserveRealFrame(0.4, 1.1);
    g.ObservePredFrame(0.4, 1.2, 1u);
    g.NoteSubmittedExtra(5u);
    g.NoteRealFrameAcquireStall(1.5);  // below 2.0 ms threshold
    CHECK(g.max_extra_cap() == 5u);
    CHECK(g.stall_bumps() == 0u);

    g.NoteRealFrameAcquireStall(4.0);
    CHECK(g.max_extra_cap() == 4u);
    g.NoteSubmittedExtra(4u);
    g.NoteRealFrameAcquireStall(4.0);
    CHECK(g.max_extra_cap() == 3u);
    g.NoteSubmittedExtra(3u);
    g.NoteRealFrameAcquireStall(4.0);
    CHECK(g.max_extra_cap() == 2u);
    g.NoteSubmittedExtra(2u);
    g.NoteRealFrameAcquireStall(4.0);
    CHECK(g.max_extra_cap() == 1u);
    CHECK(g.cooldown() == 0u);
    g.NoteSubmittedExtra(1u);
    g.NoteRealFrameAcquireStall(4.0);
    CHECK(g.max_extra_cap() == 1u);
    CHECK(g.cooldown() > 0u);
    CHECK(g.stall_bumps() == 5u);
    CHECK(g.AllowedExtraPasses(5u) == 0u);

    // Verify exponential backoff duration progression: 120 -> 240 -> 480 -> 600 (clamped).
    NativeBudgetGuard gb;
    gb.NoteSubmittedExtra(5u);
    gb.NoteRealFrameAcquireStall(4.0);
    CHECK(gb.max_extra_cap() == 4u);
    for (int i = 0; i < 119; ++i) {
      gb.NoteSubmittedExtra(4u);
    }
    CHECK(gb.max_extra_cap() == 4u);
    gb.NoteSubmittedExtra(4u);
    CHECK(gb.max_extra_cap() == 5u);

    gb.NoteSubmittedExtra(5u);
    gb.NoteRealFrameAcquireStall(4.0);
    CHECK(gb.max_extra_cap() == 4u);
    for (int i = 0; i < 239; ++i) {
      gb.NoteSubmittedExtra(4u);
    }
    CHECK(gb.max_extra_cap() == 4u);
    gb.NoteSubmittedExtra(4u);
    CHECK(gb.max_extra_cap() == 5u);

    // Step down twice more (levels 2 -> 3 -> 4), verifying cap at 600 ticks.
    gb.NoteSubmittedExtra(5u);
    gb.NoteRealFrameAcquireStall(4.0);  // level 2 -> 480
    for (int i = 0; i < 480; ++i) {
      gb.NoteSubmittedExtra(4u);
    }
    CHECK(gb.max_extra_cap() == 5u);
    gb.NoteSubmittedExtra(5u);
    gb.NoteRealFrameAcquireStall(4.0);  // level 3 -> 600 (clamped from 960)
    for (int i = 0; i < 599; ++i) {
      gb.NoteSubmittedExtra(4u);
    }
    CHECK(gb.max_extra_cap() == 4u);
    gb.NoteSubmittedExtra(4u);
    CHECK(gb.max_extra_cap() == 5u);
  }

  // 6) Sustained pred_cpu_ms = 3.2 ms (> 2.5 ms) for 4 ticks steps down multi-pass cap, never below 1.
  {
    NativeBudgetGuard g;
    g.ObserveRealFrame(0.4, 1.1);
    g.ObservePredFrame(0.4, 1.0, 1u);
    for (int i = 0; i < 3; ++i) {
      g.ObservePredFrame(3.2, 1.0, 5u);
    }
    CHECK(g.max_extra_cap() == 5u);
    g.ObservePredFrame(3.2, 1.0, 5u);
    CHECK(g.max_extra_cap() == 4u);

    for (uint32_t cur = 4u; cur >= 2u; --cur) {
      for (int i = 0; i < 4; ++i) {
        g.ObservePredFrame(3.2, 1.0, cur);
      }
      CHECK(g.max_extra_cap() == cur - 1u);
    }
    for (int i = 0; i < 8; ++i) {
      g.ObservePredFrame(3.2, 1.0, 1u);
    }
    CHECK(g.max_extra_cap() == 1u);
    CHECK(g.cooldown() == 0u);
  }

  // 7) NoteRollbackDrain: 2 ignored, 3 steps down, wrap-safe subtraction, 8 at cap 1 triggers cooldown.
  {
    NativeBudgetGuard g;
    g.NoteRollbackDrain(10u, 5u);
    g.NoteRollbackDrain(20u, 5u);
    CHECK(g.max_extra_cap() == 5u);
    CHECK(g.rollback_bumps() == 0u);
    g.NoteRollbackDrain(40u, 5u);  // 40 - 10 == 30 (inclusive window) -> 3 in window
    CHECK(g.max_extra_cap() == 4u);
    CHECK(g.rollback_bumps() == 1u);

    // Wrap-safe swap subtraction across UINT32_MAX -> 1.
    const uint32_t near_max = std::numeric_limits<uint32_t>::max() - 2u;
    g.NoteRollbackDrain(near_max, 4u);
    g.NoteRollbackDrain(near_max + 2u, 4u);
    g.NoteRollbackDrain(1u, 4u);
    CHECK(g.max_extra_cap() == 3u);
    CHECK(g.rollback_bumps() == 2u);

    // Force down to cap 1, then verify 7 rollbacks do not cool down and 8th triggers cooldown=20.
    g.NoteRollbackDrain(100u, 3u);
    g.NoteRollbackDrain(101u, 3u);
    g.NoteRollbackDrain(102u, 3u);
    g.NoteRollbackDrain(103u, 2u);
    g.NoteRollbackDrain(104u, 2u);
    g.NoteRollbackDrain(105u, 2u);
    CHECK(g.max_extra_cap() == 1u);
    for (uint32_t i = 0u; i < 7u; ++i) {
      g.NoteRollbackDrain(200u + i, 5u);
      CHECK(g.cooldown() == 0u);
    }
    g.NoteRollbackDrain(207u, 5u);
    CHECK(g.cooldown() == 20u);
    CHECK(g.AllowedExtraPasses(5u) == 0u);
  }

  // 8) OnSceneEnter() resets learned estimates, caps, and cooldown cleanly.
  {
    NativeBudgetGuard g;
    g.ObserveRealFrame(0.5, 9.0);
    g.ObservePredFrame(3.2, 8.0, 5u);
    g.NoteSubmittedExtra(5u);
    g.NoteRealFrameAcquireStall(4.0);
    g.OnSceneEnter();
    CHECK(g.max_extra_cap() == kMaxNativeExtraPasses);
    CHECK(g.real_est_ms() == 0.0);
    CHECK(g.pred_est_ms() == 0.0);
    CHECK(g.pred_cpu_est_ms() == 0.0);
    CHECK(g.cooldown() == 0u);
    CHECK(g.AllowedExtraPasses(5u) == 1u);
  }
}

void FillRotYMat4(float out[16], float radians, float tx, float ty, float tz) {
  std::memset(out, 0, 16u * sizeof(float));
  const float c = std::cos(radians);
  const float s = std::sin(radians);
  out[0] = c;
  out[2] = s;
  out[5] = 1.0f;
  out[8] = -s;
  out[10] = c;
  out[12] = tx;
  out[13] = ty;
  out[14] = tz;
  out[15] = 1.0f;
}

void TestWindowFocusAndSubmitStallPolicies() {
  // Focused, visible window allows prediction; unfocused/minimized/occluded stands down.
  CHECK(ShouldStandDownPredictionForWindowState(/*focused=*/true, /*minimized=*/false,
                                                /*occluded=*/false) == false);
  CHECK(ShouldStandDownPredictionForWindowState(/*focused=*/false, /*minimized=*/false,
                                                /*occluded=*/false) == true);
  CHECK(ShouldStandDownPredictionForWindowState(/*focused=*/true, /*minimized=*/true,
                                                /*occluded=*/false) == true);
  CHECK(ShouldStandDownPredictionForWindowState(/*focused=*/true, /*minimized=*/false,
                                                /*occluded=*/true) == true);
  CHECK(ShouldStandDownPredictionForWindowState(/*focused=*/false, /*minimized=*/true,
                                                /*occluded=*/true) == true);

  // Already-signaled swapchain fence timing observation: accept fast submits, discard CPU stalls.
  CHECK(kSubmitStallFenceDiscardMs == 2.0);
  CHECK(ShouldObserveImmediateFenceWallMs(0.0) == true);
  CHECK(ShouldObserveImmediateFenceWallMs(0.15) == true);
  CHECK(ShouldObserveImmediateFenceWallMs(2.0) == true);
  CHECK(ShouldObserveImmediateFenceWallMs(2.01) == false);
  CHECK(ShouldObserveImmediateFenceWallMs(12.5) == false);
  CHECK(ShouldObserveImmediateFenceWallMs(-0.1) == false);
  CHECK(ShouldObserveImmediateFenceWallMs(std::numeric_limits<double>::quiet_NaN()) == false);
  CHECK(ShouldObserveImmediateFenceWallMs(std::numeric_limits<double>::infinity()) == false);
}

void TestComputePredRegUsedMaskFromStaticUsage() {
  // 1) Dense static skinned VS (packed == full so const_ranges would be cleared in HLSL/GLSL):
  //    reads only c29-c32 and c50-c57 (2 bones) — must NOT mark c12-15, c21-24, or c58-65!
  StaticConstUsage dense{};
  dense.ok = true;
  dense.has_const = true;
  dense.max_reg = 57u;
  for (uint32_t r = 0u; r < 12u; ++r) dense.used[r] = true;
  for (uint32_t r = 29u; r <= 32u; ++r) dense.used[r] = true;
  for (uint32_t r = 50u; r <= 57u; ++r) dense.used[r] = true;
  const uint32_t dense_mask = ComputePredRegUsedMaskFromStaticUsage(dense);
  const uint32_t expect_dense = (0xFFu << 4u) | (0xFu << 20u);
  CHECK(dense_mask == expect_dense);
  CHECK((dense_mask & 0xFu) == 0u);          // c21-24 unused
  CHECK((dense_mask & (0xFu << 24u)) == 0u); // c12-15 unused
  CHECK((dense_mask & (0xFFu << 12u)) == 0u);// c58-65 unused

  // 2) Static shader with zero float constants read (!has_const): must return 0 (NOT c12-15!).
  StaticConstUsage no_consts{};
  no_consts.ok = true;
  no_consts.has_const = false;
  CHECK(ComputePredRegUsedMaskFromStaticUsage(no_consts) == 0u);

  // 3) Dynamic constant addressing (a0/aL): matches Xenos float_dynamic_addressing -> all 28 bits.
  StaticConstUsage dyn{};
  dyn.ok = false;
  dyn.has_dynamic_const = true;
  CHECK(ComputePredRegUsedMaskFromStaticUsage(dyn) == ((1u << kPredRegCount) - 1u));

  // 4) Invalid/malformed ucode (!ok && !has_dynamic_const): safe 0 mask.
  StaticConstUsage invalid{};
  invalid.ok = false;
  invalid.has_dynamic_const = false;
  CHECK(ComputePredRegUsedMaskFromStaticUsage(invalid) == 0u);
  CHECK(ComputePredRegUsedMaskFromUcode(nullptr, 0u) == 0u);
}

void TestBoneMatrixExtrapolationGuard() {
  constexpr float kPi = 3.14159265358979323846f;
  constexpr uint32_t kVec4s = 70u;
  constexpr uint32_t kFloats = kVec4s * 4u;

  // Direct unit checks on IsBoneMatrixExtrapolationSafe.
  float m_id[16]{};
  float m_45[16]{};
  float m_60[16]{};
  float m_90[16]{};
  float m_120[16]{};
  float m_180[16]{};
  FillRotYMat4(m_id, 0.0f, 1.0f, 0.0f, 0.0f);
  FillRotYMat4(m_45, kPi / 4.0f, 1.0f, 0.0f, 0.0f);
  FillRotYMat4(m_60, kPi / 3.0f, 1.0f, 0.0f, 0.0f);
  FillRotYMat4(m_90, kPi / 2.0f, 1.0f, 0.0f, 0.0f);
  FillRotYMat4(m_120, (2.0f * kPi) / 3.0f, 1.0f, 0.0f, 0.0f);
  FillRotYMat4(m_180, kPi, 1.0f, 0.0f, 0.0f);

  // Smooth fast kicks (45-60 deg/tick = 2700-3600 deg/s) stay smooth.
  CHECK(IsBoneMatrixExtrapolationSafe(m_45, m_id, 1.0) == true);
  CHECK(IsBoneMatrixExtrapolationSafe(m_60, m_id, 1.0) == true);
  // 90/120/180 deg wall-kick snaps & bone swaps are caught (even though DrawStep <= 2.0!).
  CHECK(IsBoneMatrixExtrapolationSafe(m_90, m_id, 1.0) == false);
  CHECK(IsBoneMatrixExtrapolationSafe(m_120, m_id, 1.0) == false);
  CHECK(IsBoneMatrixExtrapolationSafe(m_180, m_id, 1.0) == false);
  CHECK(IsBoneMatrixExtrapolationSafe(m_180, m_id, 0.5) == false);

  // Handedness flip (det_n = +1, det_p = -1) is caught.
  float m_mirror[16]{};
  std::memcpy(m_mirror, m_id, sizeof(m_mirror));
  m_mirror[0] = -1.0f;
  CHECK(IsBoneMatrixExtrapolationSafe(m_id, m_mirror, 1.0) == false);

  // Degenerate/zero non-matrix register block is ignored (does not break synthetic draws).
  float m_zero[16]{};
  m_zero[0] = 2.0f;
  CHECK(IsBoneMatrixExtrapolationSafe(m_zero, m_id, 1.0) == true);

  // Integration check in BuildNativePredictedPlan:
  // Draw 0: camera anchor (c21-24).
  // Draw 1: 4-bone skinned character (c29-32 + c50-65) doing a smooth 45 deg spin -> all rows kept.
  // Draw 2: 4-bone skinned character (c29-32 + c50-65) where bone 2 snaps 180 deg on wall kick ->
  //         ALL bone rows (c50-65) are held at tick N while world camera VP (c29-32) stays patched!
  auto make_draw = [&](uint32_t vs, uint32_t idx_cnt, uint32_t const_off) {
    Draw3DCmd d{};
    d.vs_handle = vs;
    d.ps_handle = 1u;
    d.topology = NativePrimTopology::kTriangleList;
    d.is_indexed = true;
    d.index_count = idx_cnt;
    d.vs_const_offset = const_off;
    d.vs_const_count = kFloats;
    return d;
  };
  auto meta_fn = [](const Draw3DCmd& d, uint64_t& vs, uint64_t& ps, uint32_t& used) {
    vs = d.vs_handle;
    ps = d.ps_handle;
    used = (d.vs_handle == 10u) ? 0xFu : (kPredBoneRowsMask | (0xFu << 20u));
  };

  float cam_p[16]{};
  float cam_n[16]{};
  FillIdentityCam(cam_p, 1.0f);
  FillIdentityCam(cam_n, 1.25f);

  Native3DFrameData prev_d3d{};
  Native3DFrameData cur_d3d{};
  prev_d3d.const_pool.assign(3u * kFloats, 0.0f);
  cur_d3d.const_pool.assign(3u * kFloats, 0.0f);

  // Draw 0: rigid camera anchor.
  WriteMat4(prev_d3d.const_pool, 0u, 21u, cam_p);
  WriteMat4(cur_d3d.const_pool, 0u, 21u, cam_n);
  prev_d3d.draws_3d.push_back(make_draw(10u, 36u, 0u));
  cur_d3d.draws_3d.push_back(make_draw(10u, 36u, 0u));

  // Draw 1: smooth 4-bone skinned draw (all 4 bones rotate 45 deg).
  WriteMat4(prev_d3d.const_pool, kFloats, 29u, cam_p);
  WriteMat4(cur_d3d.const_pool, kFloats, 29u, cam_n);
  for (uint32_t b = 0u; b < 4u; ++b) {
    WriteMat4(prev_d3d.const_pool, kFloats, 50u + b * 4u, m_id);
    WriteMat4(cur_d3d.const_pool, kFloats, 50u + b * 4u, m_45);
  }
  prev_d3d.draws_3d.push_back(make_draw(20u, 300u, kFloats));
  cur_d3d.draws_3d.push_back(make_draw(20u, 300u, kFloats));

  // Draw 2: 4-bone skinned wall-kick draw where bone 2 flips 180 deg (DrawStep == 2.0 <= 2.0!).
  WriteMat4(prev_d3d.const_pool, 2u * kFloats, 29u, cam_p);
  WriteMat4(cur_d3d.const_pool, 2u * kFloats, 29u, cam_n);
  for (uint32_t b = 0u; b < 4u; ++b) {
    WriteMat4(prev_d3d.const_pool, 2u * kFloats, 50u + b * 4u, m_id);
    WriteMat4(cur_d3d.const_pool, 2u * kFloats, 50u + b * 4u, (b == 2u) ? m_180 : m_45);
  }
  prev_d3d.draws_3d.push_back(make_draw(20u, 450u, 2u * kFloats));
  cur_d3d.draws_3d.push_back(make_draw(20u, 450u, 2u * kFloats));

  NativeCaptureSlot prev_slot{};
  NativeCaptureSlot cur_slot{};
  BuildNativeCaptureSlot(1u, prev_d3d, meta_fn, prev_slot);
  BuildNativeCaptureSlot(2u, cur_d3d, meta_fn, cur_slot);

  PairScratch pair_scratch{};
  CameraScratch cam_scratch{};
  std::vector<DrawConsts> view_cur;
  std::vector<DrawConsts> view_prev;
  std::vector<uint32_t> cur_partners;
  NativePredictedPlan plan{};
  BuildNativePredictedPlan(cur_slot, prev_slot, nullptr, {}, 1.0, pair_scratch, cam_scratch,
                           view_cur, view_prev, cur_partners, plan);

  CHECK(plan.status == StandDown::kNone);
  CHECK(plan.draws.size() == 3u);
  // Smooth draw keeps both bones and world camera VP.
  CHECK(plan.draws[1].rows == (kPredBoneRowsMask | (0xFu << 20u)));
  // Wall-kick 180-deg flip draw holds ALL 4 bone groups (zero vortex / joint tear) while keeping
  // c29-c32 camera VP extrapolated so character stays locked to camera.
  CHECK((plan.draws[2].rows & kPredBoneRowsMask) == 0u);
  CHECK(plan.draws[2].rows == (0xFu << 20u));

  NativePredConstPatch patch{};
  PatchDrawConstantsForFraction(0.75f, cur_d3d, cur_slot, prev_slot, plan, patch);
  CHECK(patch.draw_override_offset[2] != UINT32_MAX);
  const size_t off2 = static_cast<size_t>(patch.draw_override_offset[2]);
  // Camera VP c32.x extrapolated: 1.25 + 0.75 * 0.25 = 1.4375.
  CHECK(ApproxEq(patch.patched_const_pool[off2 + 32u * 4u], 1.4375f));
  // Bone 2 (c58.x) held at tick N (-1.0), NOT exploded to -2.5!
  CHECK(ApproxEq(patch.patched_const_pool[off2 + 58u * 4u], -1.0f));
  // Bone 0 (c50.x) also held at tick N (cos 45 deg), preventing joint tear against bone 2!
  CHECK(ApproxEq(patch.patched_const_pool[off2 + 50u * 4u], m_45[0]));
}

}  // namespace

int main() {
  TestVsyncStanddownAndTargetExtraPasses();
  TestComputePredRegUsedMask();
  TestPredictPlanAndSharedConstOffsetNoConflict();
  TestCameraCutDrawStepDampAndFallback();
  TestAnalyzeFrameStatefulRts();
  TestDecidePredictedSlotActionLatencyInvariants();
  TestNativeBudgetGuardRampAndStepDown();
  TestWindowFocusAndSubmitStallPolicies();
  TestComputePredRegUsedMaskFromStaticUsage();
  TestBoneMatrixExtrapolationGuard();
  if (g_failures != 0) {
    std::printf("FAILED: %d checks, %d failures\n", g_checks, g_failures);
    return 1;
  }
  std::printf("PASSED: %d checks, 0 failures\n", g_checks);
  return 0;
}
