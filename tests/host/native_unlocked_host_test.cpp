// Host test for src/render/doa4_native_unlocked.h (doa4_native >60 FPS policy, prediction
// extraction/patching, and stateful RT analysis).
// Built and run by run_native_unlocked_test.bat (POSIX-compatible with -DREX_UNLOCKED_HOST_TEST=1).

#include "render/doa4_native_unlocked.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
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
using doa4::native_render::Draw2DCmd;
using doa4::native_render::Draw3DCmd;
using doa4::native_render::kMaxNativeExtraPasses;
using doa4::native_render::kNativeCameraCutThreshold;
using doa4::native_render::kNativeDrawStepThreshold;
using doa4::native_render::kPredXenosRegIndices;
using doa4::native_render::Native3DFrameData;
using doa4::native_render::NativeCaptureSlot;
using doa4::native_render::NativeCmdEntry;
using doa4::native_render::NativeCmdType;
using doa4::native_render::NativeFrameBundle;
using doa4::native_render::NativePredConstPatch;
using doa4::native_render::NativePredictedPlan;
using doa4::native_render::NativePresentMode;
using doa4::native_render::NativePrimTopology;
using doa4::native_render::NativeStatefulRtScan;
using doa4::native_render::PatchDrawConstantsForFraction;
using doa4::native_render::ResolveCmd;
using doa4::native_render::SetRenderTargetCmd;
using doa4::native_render::ShouldStandDownForNativeVsync;
using doa4::native_render::XenosConstSlotRange;
using rex::gpu::unlocked::CameraScratch;
using rex::gpu::unlocked::DrawConsts;
using rex::gpu::unlocked::kNoPartner;
using rex::gpu::unlocked::kPredRegCount;
using rex::gpu::unlocked::PairScratch;
using rex::gpu::unlocked::Rate;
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

  // 5a) Offscreen RT 0x5000 drawn before any clear -> has_persistent_offscreen_load == true.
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
  }

  // 5b) Offscreen RT 0x5000 cleared before drawing -> has_persistent_offscreen_load == false.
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
    b.d3d.draws_3d.push_back(Draw3DCmd{});
    b.cmds.order.push_back(NativeCmdEntry{NativeCmdType::kDraw3D, 0u});
    AnalyzeFrameStatefulRts(b, scan);
    CHECK(scan.has_persistent_offscreen_load == false);
  }
}

}  // namespace

int main() {
  TestVsyncStanddownAndTargetExtraPasses();
  TestComputePredRegUsedMask();
  TestPredictPlanAndSharedConstOffsetNoConflict();
  TestCameraCutDrawStepDampAndFallback();
  TestAnalyzeFrameStatefulRts();
  if (g_failures != 0) {
    std::printf("FAILED: %d checks, %d failures\n", g_checks, g_failures);
    return 1;
  }
  std::printf("PASSED: %d checks, 0 failures\n", g_checks);
  return 0;
}
