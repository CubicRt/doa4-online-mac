// Clean-binding Xenos microcode -> HLSL SM5_1 translator for doa4_native Tier 2 shaders.
// No C++14 digit separators are used in this file (tools/rollback_patch.py compatibility).

#include "render/doa4_native_ucode_hlsl.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>
#include <rex/xenos/ucode.h>

namespace doa4::native_render {
namespace {

using rex::xenos::FetchOpDimension;
using rex::xenos::SignedRepeatingFractionMode;
using rex::xenos::VertexFormat;
using rex::xenos::ucode::AluInstruction;
using rex::xenos::ucode::AluScalarOpcode;
using rex::xenos::ucode::AluVectorOpcode;
using rex::xenos::ucode::ControlFlowInstruction;
using rex::xenos::ucode::ControlFlowOpcode;
using rex::xenos::ucode::ExportRegister;
using rex::xenos::ucode::FetchDestinationSwizzle;
using rex::xenos::ucode::FetchInstruction;
using rex::xenos::ucode::FetchOpcode;
using rex::xenos::ucode::GetFetchDestinationComponentSwizzle;
using rex::xenos::ucode::IsControlFlowOpcodeEnd;
using rex::xenos::ucode::IsControlFlowOpcodeExec;
using rex::xenos::ucode::TextureFetchInstruction;
using rex::xenos::ucode::UnpackControlFlowInstructions;
using rex::xenos::ucode::VertexFetchInstruction;

constexpr uint32_t kMaxSamplers = 16u;
constexpr uint32_t kMaxVfetchBuffers = 8u;
constexpr uint32_t kMaxTempRegs = 64u;
constexpr uint32_t kCfGuardLimit = 16384u;

const char kCompChars[4] = {'x', 'y', 'z', 'w'};

uint32_t GetVecOpCount(AluVectorOpcode op) {
  switch (op) {
    case AluVectorOpcode::kFrc:
    case AluVectorOpcode::kTrunc:
    case AluVectorOpcode::kFloor:
    case AluVectorOpcode::kMax4:
      return 1u;
    case AluVectorOpcode::kMad:
    case AluVectorOpcode::kCndEq:
    case AluVectorOpcode::kCndGe:
    case AluVectorOpcode::kCndGt:
    case AluVectorOpcode::kDp2Add:
      return 3u;
    default:
      return 2u;
  }
}

bool VecOpChangesState(AluVectorOpcode op) {
  switch (op) {
    case AluVectorOpcode::kSetpEqPush:
    case AluVectorOpcode::kSetpNePush:
    case AluVectorOpcode::kSetpGtPush:
    case AluVectorOpcode::kSetpGePush:
    case AluVectorOpcode::kKillEq:
    case AluVectorOpcode::kKillGt:
    case AluVectorOpcode::kKillGe:
    case AluVectorOpcode::kKillNe:
    case AluVectorOpcode::kMaxA:
      return true;
    default:
      return false;
  }
}

bool VecOpKillsPixel(AluVectorOpcode op) {
  return op == AluVectorOpcode::kKillEq || op == AluVectorOpcode::kKillGt ||
         op == AluVectorOpcode::kKillGe || op == AluVectorOpcode::kKillNe;
}

bool ScaOpIsConstReg(AluScalarOpcode op) {
  return op == AluScalarOpcode::kMulsc0 || op == AluScalarOpcode::kMulsc1 ||
         op == AluScalarOpcode::kAddsc0 || op == AluScalarOpcode::kAddsc1 ||
         op == AluScalarOpcode::kSubsc0 || op == AluScalarOpcode::kSubsc1;
}

bool ScaOpKillsPixel(AluScalarOpcode op) {
  return op == AluScalarOpcode::kKillsEq || op == AluScalarOpcode::kKillsGt ||
         op == AluScalarOpcode::kKillsGe || op == AluScalarOpcode::kKillsNe ||
         op == AluScalarOpcode::kKillsOne;
}

bool ScaOpUsesTwoComps(AluScalarOpcode op) {
  switch (op) {
    case AluScalarOpcode::kAdds:
    case AluScalarOpcode::kMuls:
    case AluScalarOpcode::kMulsPrev2:
    case AluScalarOpcode::kMaxs:
    case AluScalarOpcode::kMins:
    case AluScalarOpcode::kMaxAs:
    case AluScalarOpcode::kMaxAsf:
    case AluScalarOpcode::kSubs:
      return true;
    default:
      return false;
  }
}

bool ScaOpUpdatesPs(AluScalarOpcode op) {
  return op != AluScalarOpcode::kRetainPrev;
}

bool IsFlowControlCfOpcode(ControlFlowOpcode op) {
  return op == ControlFlowOpcode::kLoopStart || op == ControlFlowOpcode::kLoopEnd ||
         op == ControlFlowOpcode::kCondCall || op == ControlFlowOpcode::kReturn ||
         op == ControlFlowOpcode::kCondJmp;
}

bool IsCondExecEndOpcode(ControlFlowOpcode op) {
  return op == ControlFlowOpcode::kCondExecEnd || op == ControlFlowOpcode::kCondExecPredEnd ||
         op == ControlFlowOpcode::kCondExecPredCleanEnd;
}

std::string FormatFloat(float v) {
  if (!std::isfinite(v)) {
    return "0.0";
  }
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.9g", static_cast<double>(v));
  std::string s(buf);
  if (s.find('.') == std::string::npos && s.find('e') == std::string::npos &&
      s.find('E') == std::string::npos) {
    s += ".0";
  }
  return s;
}

std::string FormatMask(uint32_t mask) {
  std::string s;
  for (uint32_t c = 0; c < 4u; ++c) {
    if ((mask & (1u << c)) != 0u) {
      s.push_back(kCompChars[c]);
    }
  }
  return s;
}

uint32_t FormatWordCount(VertexFormat fmt) {
  switch (fmt) {
    case VertexFormat::k_8_8_8_8:
    case VertexFormat::k_2_10_10_10:
    case VertexFormat::k_10_11_11:
    case VertexFormat::k_11_11_10:
    case VertexFormat::k_16_16:
    case VertexFormat::k_16_16_FLOAT:
    case VertexFormat::k_32:
    case VertexFormat::k_32_FLOAT:
      return 1u;
    case VertexFormat::k_16_16_16_16:
    case VertexFormat::k_16_16_16_16_FLOAT:
    case VertexFormat::k_32_32:
    case VertexFormat::k_32_32_FLOAT:
      return 2u;
    case VertexFormat::k_32_32_32_FLOAT:
      return 3u;
    case VertexFormat::k_32_32_32_32:
    case VertexFormat::k_32_32_32_32_FLOAT:
      return 4u;
    default:
      return 0u;
  }
}

uint8_t NormalizeSamplerDim(FetchOpDimension dim) {
  switch (dim) {
    case FetchOpDimension::k1D:
      return 0u;
    case FetchOpDimension::k2D:
      return 1u;
    case FetchOpDimension::k3DOrStacked:
      return 2u;
    case FetchOpDimension::kCube:
      return 3u;
    default:
      return 1u;
  }
}

struct ResolvedVfetch {
  bool is_mini = false;
  bool predicated = false;
  bool pred_cond = true;
  uint32_t vf_slot = 0;
  uint32_t src_reg = 0;
  bool src_rel = false;
  uint32_t src_swiz = 0;
  uint32_t dst_reg = 0;
  bool dst_rel = false;
  uint32_t dst_swiz = 0;
  VertexFormat format = VertexFormat::kUndefined;
  bool is_signed = false;
  bool is_integer = false;
  SignedRepeatingFractionMode rf_mode = SignedRepeatingFractionMode::kZeroClampMinusOne;
  bool is_index_rounded = false;
  uint32_t stride_dwords = 0;
  int32_t offset_dwords = 0;
  int32_t exp_adjust = 0;
  bool uses_memory = false;
  bool recompute_local_addr = false;
};

struct RawVfetchState {
  bool valid = false;
  uint32_t instr_idx = 0;
  bool has_memory = false;
  uint32_t vf_slot = 0;
  uint32_t src_reg = 0;
  bool src_rel = false;
  uint32_t src_swiz = 0;
  bool is_index_rounded = false;
  uint32_t stride_dwords = 0;
};

uint32_t CombineSwizzle(uint32_t orig_swiz, const uint32_t elem_swiz[4]) {
  uint32_t out = 0u;
  for (uint32_t c = 0; c < 4u; ++c) {
    const uint32_t os = static_cast<uint32_t>(GetFetchDestinationComponentSwizzle(orig_swiz, c));
    const uint32_t mapped = (os <= 3u) ? elem_swiz[os] : os;
    out |= (mapped & 0x7u) << (c * 3u);
  }
  return out;
}

bool SwizzleReadsAnyComponent(uint32_t swiz) {
  for (uint32_t c = 0; c < 4u; ++c) {
    if (static_cast<uint32_t>(GetFetchDestinationComponentSwizzle(swiz, c)) <= 3u) {
      return true;
    }
  }
  return false;
}

ResolvedVfetch ResolveVertexFetch(const VertexFetchInstruction& raw_op,
                                  uint32_t instr_idx,
                                  uint32_t body_instr_index,
                                  const std::unordered_map<uint32_t, const XenosVfetchPatchSlot*>& patch_map,
                                  const GuestVertexDeclKey* vertex_decl,
                                  uint8_t override_stream0_stride_dwords,
                                  RawVfetchState& prev_full) {
  ResolvedVfetch r;
  r.is_mini = raw_op.IsMiniFetch();
  r.predicated = raw_op.IsPredicated();
  r.pred_cond = raw_op.GetPredicateCondition();
  r.dst_reg = raw_op.GetDest();
  r.dst_rel = raw_op.IsDestRelative();
  r.dst_swiz = raw_op.GetDestSwizzle();
  r.format = raw_op.GetDataFormat();
  r.is_signed = raw_op.IsSigned();
  r.is_integer = !raw_op.IsNormalized();
  r.rf_mode = raw_op.GetSignedRFMode();
  r.exp_adjust = raw_op.GetExpAdjust();
  r.offset_dwords = raw_op.GetOffset();

  VertexFetchInstruction base_op = raw_op;
  const auto pit = patch_map.find(body_instr_index);
  if (pit != patch_map.end() && vertex_decl != nullptr) {
    const XenosVfetchPatchSlot& patch = *pit->second;
    const bool has_orig = (patch.orig_dwords[0] | patch.orig_dwords[1] | patch.orig_dwords[2]) != 0u;
    if (has_orig) {
      std::memcpy(&base_op, patch.orig_dwords, sizeof(base_op));
    }
    r.is_mini = base_op.IsMiniFetch();
    r.dst_reg = base_op.GetDest();
    r.dst_rel = base_op.IsDestRelative();
    r.dst_swiz = base_op.GetDestSwizzle();
    r.rf_mode = base_op.GetSignedRFMode();
    r.exp_adjust = base_op.GetExpAdjust();
    if (base_op.IsMiniFetch() && prev_full.valid) {
      r.is_index_rounded = prev_full.is_index_rounded;
      r.src_reg = prev_full.src_reg;
      r.src_rel = prev_full.src_rel;
      r.src_swiz = prev_full.src_swiz;
    } else {
      r.is_index_rounded = base_op.IsIndexRounded();
      r.src_reg = base_op.GetSrcReg();
      r.src_rel = base_op.IsSrcRelative();
      r.src_swiz = base_op.GetSrcSwizzle();
    }

    const uint32_t elem_count = std::min<uint32_t>(vertex_decl->element_count, 32u);
    const GuestVertexElement* matched = nullptr;
    for (uint32_t i = 0; i < elem_count; ++i) {
      const GuestVertexElement& e = vertex_decl->elements[i];
      if (e.usage == patch.usage && e.usage_index == patch.usage_index) {
        matched = &e;
        break;
      }
    }

    if (matched != nullptr) {
      const uint32_t stream = std::min<uint32_t>(matched->stream, 15u);
      const uint32_t t = matched->type;
      r.vf_slot = 95u - stream;
      r.format = static_cast<VertexFormat>(t & 0x3Fu);
      r.is_signed = ((t >> 8u) & 1u) != 0u;
      r.is_integer = ((t >> 9u) & 1u) != 0u;
      uint32_t elem_swiz[4] = {
          (t >> 10u) & 0x7u,
          (t >> 13u) & 0x7u,
          (t >> 16u) & 0x7u,
          (t >> 19u) & 0x7u,
      };
      // Match 8275CBC0.c:83-97: k8in16 decl type swaps X<->Y and Z<->W on real components.
      if ((t & 0xC0u) == 0x40u) {
        for (uint32_t c = 0; c < 4u; ++c) {
          if (elem_swiz[c] <= 3u) {
            elem_swiz[c] ^= 1u;
          }
        }
      }
      r.dst_swiz = CombineSwizzle(base_op.GetDestSwizzle(), elem_swiz);
      r.offset_dwords = static_cast<int32_t>(matched->offset >> 2u);
      r.stride_dwords = (stream == 0u && override_stream0_stride_dwords != 0u)
                            ? static_cast<uint32_t>(override_stream0_stride_dwords)
                            : static_cast<uint32_t>(vertex_decl->stream_strides_dwords[stream]);
    } else {
      // Unmatched element per 8275CBC0.c:63-68 -> vf95 constant (0,0,0,1).
      r.vf_slot = 95u;
      r.format = VertexFormat::k_8_8_8_8;
      r.is_signed = false;
      r.is_integer = false;
      const uint32_t fallback_swiz[4] = {4u, 4u, 4u, 5u};
      r.dst_swiz = CombineSwizzle(base_op.GetDestSwizzle(), fallback_swiz);
      r.offset_dwords = 0;
      r.stride_dwords = (override_stream0_stride_dwords != 0u)
                            ? static_cast<uint32_t>(override_stream0_stride_dwords)
                            : static_cast<uint32_t>(vertex_decl->stream_strides_dwords[0]);
    }

    r.uses_memory = SwizzleReadsAnyComponent(r.dst_swiz) && FormatWordCount(r.format) > 0u;
    if (!r.is_mini) {
      prev_full = RawVfetchState{true, instr_idx, r.uses_memory, r.vf_slot, r.src_reg, r.src_rel,
                                 r.src_swiz, r.is_index_rounded, r.stride_dwords};
    } else if (!prev_full.valid || r.vf_slot != prev_full.vf_slot ||
               r.stride_dwords != prev_full.stride_dwords) {
      // Patched vfetch_mini switched stream/stride: compute local base without clobbering prev_full.
      r.recompute_local_addr = true;
    }
    return r;
  } else if (r.is_mini) {
    if (prev_full.valid) {
      r.vf_slot = prev_full.vf_slot;
      r.src_reg = prev_full.src_reg;
      r.src_rel = prev_full.src_rel;
      r.src_swiz = prev_full.src_swiz;
      r.is_index_rounded = prev_full.is_index_rounded;
      r.stride_dwords = prev_full.stride_dwords;
    }
  } else {
    r.vf_slot = base_op.GetFetchConstantIndex();
    r.src_reg = base_op.GetSrcReg();
    r.src_rel = base_op.IsSrcRelative();
    r.src_swiz = base_op.GetSrcSwizzle();
    r.is_index_rounded = base_op.IsIndexRounded();
    r.stride_dwords = base_op.GetStride();
    if (r.vf_slot == 95u && override_stream0_stride_dwords != 0u) {
      r.stride_dwords = override_stream0_stride_dwords;
    }
    r.uses_memory = SwizzleReadsAnyComponent(r.dst_swiz) && FormatWordCount(r.format) > 0u;
    prev_full = RawVfetchState{true, instr_idx, r.uses_memory, r.vf_slot, r.src_reg, r.src_rel,
                               r.src_swiz, r.is_index_rounded, r.stride_dwords};
    return r;
  }

  r.uses_memory = SwizzleReadsAnyComponent(r.dst_swiz) && FormatWordCount(r.format) > 0u;
  return r;
}

struct InterpInfo {
  uint8_t reg_index = 0;
  uint8_t semantic_id = 0;
  uint8_t comp_mask = 0xFu;
};

struct PreScanState {
  uint32_t cf_pair_bound = 0;
  uint32_t cf_count = 0;
  uint32_t num_regs = 1;
  bool has_flow_control = false;
  bool use_structured_loops = false;
  bool has_cond_exec_end = false;
  bool uses_a0 = false;
  bool uses_aL = false;
  bool uses_rel_temp = false;
  bool uses_p0 = false;
  bool uses_ps = false;
  bool uses_discard = false;
  bool writes_depth = false;
  bool writes_pos = false;
  bool uses_param_gen = false;
  uint8_t param_gen_pos = 0;
  bool uses_bswap = false;
  bool uses_xe_mul = false;
  bool uses_rcpc = false;
  bool uses_rcpf = false;
  bool uses_rsqc = false;
  bool uses_rsqf = false;
  bool uses_logc = false;
  bool uses_muls_prev2 = false;
  bool uses_cube_dir = false;
  bool uses_tex_swiz = false;
  bool uses_tex_lod_grad = false;
  bool uses_vfetch = false;
  bool uses_vf_fmt[64]{};
  bool remap_consts = false;
  std::array<uint16_t, 256u> guest_to_packed{};
  uint32_t written_color_mask = 0;
  std::set<uint8_t> exported_vs_regs;

  std::vector<XenosUsedSamplerBinding> samplers;
  std::unordered_map<uint8_t, uint32_t> sampler_key_to_host;
  std::vector<XenosUsedVfetchBinding> vfetch_buffers;
  std::unordered_map<uint8_t, uint32_t> vf_slot_to_host;
  std::set<uint32_t> force_addr_instrs;

  std::vector<InterpInfo> vs_outputs;
  std::vector<uint8_t> vs_extra_zeros;
  std::vector<InterpInfo> ps_inputs;
  std::vector<uint8_t> semantic_ids;
};

int RegisterSampler(PreScanState& st, uint8_t guest_slot, FetchOpDimension dim, std::string& err) {
  const uint8_t ndim = NormalizeSamplerDim(dim);
  const uint8_t key = static_cast<uint8_t>((guest_slot << 2u) | ((ndim == 0u ? 1u : ndim) & 3u));
  const auto it = st.sampler_key_to_host.find(key);
  if (it != st.sampler_key_to_host.end()) {
    if (ndim == 1u) {
      st.samplers[it->second].dimension = 1u;
    }
    return static_cast<int>(it->second);
  }
  if (st.samplers.size() >= kMaxSamplers) {
    err = "Exceeded maximum of 16 unique texture samplers";
    return -1;
  }
  const uint32_t host = static_cast<uint32_t>(st.samplers.size());
  st.samplers.push_back(XenosUsedSamplerBinding{guest_slot, static_cast<uint8_t>(host), ndim});
  st.sampler_key_to_host[key] = host;
  return static_cast<int>(host);
}

void BumpReg(PreScanState& st, uint32_t idx) {
  if (idx < kMaxTempRegs && idx + 1u > st.num_regs) {
    st.num_regs = idx + 1u;
  }
}

void TrackAluHelpers(const AluInstruction& op, PreScanState& st) {
  const AluVectorOpcode vop = op.GetVectorOpcode();
  const AluScalarOpcode sop = op.GetScalarOpcode();
  switch (vop) {
    case AluVectorOpcode::kMul:
    case AluVectorOpcode::kMad:
    case AluVectorOpcode::kDp4:
    case AluVectorOpcode::kDp3:
    case AluVectorOpcode::kDp2Add:
    case AluVectorOpcode::kDst:
      st.uses_xe_mul = true;
      break;
    case AluVectorOpcode::kMaxA:
      st.uses_a0 = true;
      break;
    case AluVectorOpcode::kSetpEqPush:
    case AluVectorOpcode::kSetpNePush:
    case AluVectorOpcode::kSetpGtPush:
    case AluVectorOpcode::kSetpGePush:
      st.uses_p0 = true;
      break;
    case AluVectorOpcode::kKillEq:
    case AluVectorOpcode::kKillGt:
    case AluVectorOpcode::kKillGe:
    case AluVectorOpcode::kKillNe:
      st.uses_discard = true;
      break;
    default:
      break;
  }
  switch (sop) {
    case AluScalarOpcode::kMuls:
    case AluScalarOpcode::kMulsPrev:
    case AluScalarOpcode::kMulsc0:
    case AluScalarOpcode::kMulsc1:
      st.uses_xe_mul = true;
      break;
    case AluScalarOpcode::kMulsPrev2:
      st.uses_xe_mul = true;
      st.uses_muls_prev2 = true;
      break;
    case AluScalarOpcode::kRcpc:
      st.uses_rcpc = true;
      break;
    case AluScalarOpcode::kRcpf:
      st.uses_rcpf = true;
      break;
    case AluScalarOpcode::kRsqc:
      st.uses_rsqc = true;
      break;
    case AluScalarOpcode::kRsqf:
      st.uses_rsqf = true;
      break;
    case AluScalarOpcode::kLogc:
      st.uses_logc = true;
      break;
    case AluScalarOpcode::kMaxAs:
    case AluScalarOpcode::kMaxAsf:
      st.uses_a0 = true;
      break;
    case AluScalarOpcode::kSetpEq:
    case AluScalarOpcode::kSetpNe:
    case AluScalarOpcode::kSetpGt:
    case AluScalarOpcode::kSetpGe:
    case AluScalarOpcode::kSetpInv:
    case AluScalarOpcode::kSetpPop:
    case AluScalarOpcode::kSetpClr:
    case AluScalarOpcode::kSetpRstr:
      st.uses_p0 = true;
      break;
    case AluScalarOpcode::kKillsEq:
    case AluScalarOpcode::kKillsGt:
    case AluScalarOpcode::kKillsGe:
    case AluScalarOpcode::kKillsNe:
    case AluScalarOpcode::kKillsOne:
      st.uses_discard = true;
      break;
    default:
      break;
  }
  if (op.IsPredicated()) {
    st.uses_p0 = true;
  }
  if (op.GetScalarWriteMask() != 0u || sop != AluScalarOpcode::kRetainPrev) {
    st.uses_ps = true;
  }
  if (op.IsConst0Addressed() || op.IsConst1Addressed()) {
    if (op.IsConstAddressRegisterRelative()) {
      st.uses_a0 = true;
    } else {
      st.uses_aL = true;
    }
  }
  if (op.IsVectorDestRelative() || op.IsScalarDestRelative()) {
    st.uses_aL = true;
    if (!op.IsExport()) {
      st.uses_rel_temp = true;
    }
  }
  const uint32_t vcnt = GetVecOpCount(vop);
  for (uint32_t i = 1; i <= vcnt; ++i) {
    if (op.IsSrcTemp(i)) {
      const uint32_t reg = op.GetSrcReg(i);
      BumpReg(st, AluInstruction::GetSrcTempReg(reg));
      if (AluInstruction::IsSrcTempRelative(reg)) {
        st.uses_aL = true;
        st.uses_rel_temp = true;
      }
    }
  }
  if (ScaOpIsConstReg(sop)) {
    BumpReg(st, op.GetScalarConstRegOpSrcTempReg());
  } else if (sop != AluScalarOpcode::kRetainPrev && sop != AluScalarOpcode::kSetpClr) {
    if (op.IsSrcTemp(3)) {
      const uint32_t reg = op.GetSrcReg(3);
      BumpReg(st, AluInstruction::GetSrcTempReg(reg));
      if (AluInstruction::IsSrcTempRelative(reg)) {
        st.uses_aL = true;
        st.uses_rel_temp = true;
      }
    }
  }
}

bool ExtractExecFields(const ControlFlowInstruction& cf,
                       uint32_t& out_addr,
                       uint32_t& out_count,
                       uint32_t& out_seq,
                       bool& out_is_end) {
  const ControlFlowOpcode op = cf.GetOpcode();
  if (!IsControlFlowOpcodeExec(op)) {
    return false;
  }
  out_is_end = IsControlFlowOpcodeEnd(op);
  if (op == ControlFlowOpcode::kExec || op == ControlFlowOpcode::kExecEnd) {
    out_addr = cf.exec.GetAddress();
    out_count = cf.exec.GetCount();
    out_seq = cf.exec.GetSequence();
  } else if (op == ControlFlowOpcode::kCondExecPred || op == ControlFlowOpcode::kCondExecPredEnd) {
    out_addr = cf.cond_exec_pred.GetAddress();
    out_count = cf.cond_exec_pred.GetCount();
    out_seq = cf.cond_exec_pred.GetSequence();
  } else {
    out_addr = cf.cond_exec.GetAddress();
    out_count = cf.cond_exec.GetCount();
    out_seq = cf.cond_exec.GetSequence();
  }
  return true;
}

bool RunPreScan(const XenosShaderTranslateInput& input,
                const std::unordered_map<uint32_t, const XenosVfetchPatchSlot*>& patch_map,
                PreScanState& st,
                std::string& error) {
  const uint32_t total_triples = input.ucode_dword_count / 3u;
  st.cf_pair_bound = total_triples;
  for (uint32_t i = 0; i < st.cf_pair_bound; ++i) {
    ControlFlowInstruction ab[2]{};
    UnpackControlFlowInstructions(input.host_ucode_dwords + static_cast<size_t>(i) * 3u, ab);
    for (uint32_t j = 0; j < 2u; ++j) {
      uint32_t exec_addr = 0u;
      uint32_t exec_count = 0u;
      uint32_t seq = 0u;
      bool is_end = false;
      if (ExtractExecFields(ab[j], exec_addr, exec_count, seq, is_end) && exec_count > 0u) {
        st.cf_pair_bound = std::min(st.cf_pair_bound, exec_addr);
      }
    }
  }
  if (st.cf_pair_bound == 0u) {
    error = "Shader contains no control-flow pairs";
    return false;
  }
  st.cf_count = st.cf_pair_bound * 2u;

  const bool is_vs = (input.stage == XenosShaderStage::kVertex);
  const uint32_t sq_regs =
      is_vs ? (input.sq_program_cntl & 0x3Fu) : ((input.sq_program_cntl >> 8u) & 0x3Fu);
  st.num_regs = std::clamp<uint32_t>(sq_regs + 1u, 1u, kMaxTempRegs);

  RawVfetchState prev_full;
  std::set<uint8_t> used_vf_slots;
  bool has_any_loop = false;
  bool has_general_flow = false;
  struct LoopFrame {
    uint32_t start_cf = 0;
    uint32_t loop_id = 0;
    uint32_t skip_addr = 0;
  };
  std::vector<LoopFrame> loop_stack;
  bool loops_are_structured = true;

  for (uint32_t i = 0; i < st.cf_pair_bound; ++i) {
    ControlFlowInstruction ab[2]{};
    UnpackControlFlowInstructions(input.host_ucode_dwords + static_cast<size_t>(i) * 3u, ab);
    for (uint32_t j = 0; j < 2u; ++j) {
      const uint32_t cf_idx = i * 2u + j;
      const ControlFlowInstruction& cf = ab[j];
      const ControlFlowOpcode cf_op = cf.GetOpcode();
      if (IsFlowControlCfOpcode(cf_op)) {
        st.has_flow_control = true;
      }
      if (cf_op == ControlFlowOpcode::kCondCall || cf_op == ControlFlowOpcode::kReturn ||
          cf_op == ControlFlowOpcode::kCondJmp) {
        has_general_flow = true;
      }
      if (cf_op == ControlFlowOpcode::kLoopStart) {
        has_any_loop = true;
        st.uses_aL = true;
        if (loop_stack.size() >= 4u) {
          loops_are_structured = false;
        } else {
          loop_stack.push_back(
              LoopFrame{cf_idx, cf.loop_start.GetLoopID(), cf.loop_start.GetAddress()});
        }
      } else if (cf_op == ControlFlowOpcode::kLoopEnd) {
        has_any_loop = true;
        st.uses_aL = true;
        if (loop_stack.empty()) {
          loops_are_structured = false;
        } else {
          const LoopFrame top = loop_stack.back();
          loop_stack.pop_back();
          if (top.loop_id != cf.loop_end.GetLoopID() ||
              top.skip_addr != cf_idx + 1u ||
              cf.loop_end.GetAddress() != top.start_cf + 1u) {
            loops_are_structured = false;
          }
        }
      }
      if (cf_op == ControlFlowOpcode::kCondExecPred ||
          cf_op == ControlFlowOpcode::kCondExecPredEnd ||
          (cf_op == ControlFlowOpcode::kLoopEnd && cf.loop_end.IsPredicatedBreak()) ||
          (cf_op == ControlFlowOpcode::kCondCall && cf.cond_call.IsPredicated()) ||
          (cf_op == ControlFlowOpcode::kCondJmp && cf.cond_jmp.IsPredicated())) {
        st.uses_p0 = true;
      }
      if (IsCondExecEndOpcode(cf_op)) {
        st.has_cond_exec_end = true;
        if (!loop_stack.empty()) {
          loops_are_structured = false;
        }
      }
      if (cf_op == ControlFlowOpcode::kExecEnd && !loop_stack.empty()) {
        loops_are_structured = false;
      }

      uint32_t exec_addr = 0u;
      uint32_t exec_count = 0u;
      uint32_t seq = 0u;
      bool is_end = false;
      if (!ExtractExecFields(cf, exec_addr, exec_count, seq, is_end)) {
        continue;
      }
      for (uint32_t k = 0; k < exec_count; ++k, seq >>= 2u) {
        const uint32_t instr_idx = exec_addr + k;
        if (instr_idx >= total_triples) {
          error = "Exec instruction address exceeds microcode size";
          return false;
        }
        const uint32_t* ptr = input.host_ucode_dwords + static_cast<size_t>(instr_idx) * 3u;
        if ((seq & 1u) != 0u) {
          FetchInstruction fop{};
          std::memcpy(&fop, ptr, sizeof(fop));
          if (fop.IsPredicated()) {
            st.uses_p0 = true;
          }
          if (fop.GetOpcode() == FetchOpcode::kVertexFetch) {
            const uint32_t body_idx = instr_idx >= st.cf_pair_bound ? (instr_idx - st.cf_pair_bound) : 0u;
            const ResolvedVfetch vf =
                ResolveVertexFetch(fop.GetVertexFetch(), instr_idx, body_idx, patch_map,
                                   input.vertex_decl, input.override_stream0_stride_dwords,
                                   prev_full);
            BumpReg(st, vf.dst_reg);
            if (!vf.is_mini || vf.recompute_local_addr) {
              BumpReg(st, vf.src_reg);
            }
            if (((!vf.is_mini || vf.recompute_local_addr) && vf.src_rel) || vf.dst_rel) {
              st.uses_aL = true;
              st.uses_rel_temp = true;
            }
            st.uses_vfetch = true;
            if (vf.uses_memory) {
              if (vf.is_mini && !vf.recompute_local_addr && prev_full.valid &&
                  !prev_full.has_memory) {
                st.force_addr_instrs.insert(prev_full.instr_idx);
                used_vf_slots.insert(static_cast<uint8_t>(prev_full.vf_slot));
                prev_full.has_memory = true;
              }
              st.uses_bswap = true;
              const uint32_t fi = static_cast<uint32_t>(vf.format);
              if (fi < 64u) {
                st.uses_vf_fmt[fi] = true;
              }
              used_vf_slots.insert(static_cast<uint8_t>(vf.vf_slot));
            }
          } else {
            const TextureFetchInstruction& top = fop.GetTextureFetch();
            const FetchOpcode fcode = top.GetOpcode();
            BumpReg(st, top.GetSrcReg());
            if (top.IsSrcRelative() || top.IsDestRelative()) {
              st.uses_aL = true;
              st.uses_rel_temp = true;
            }
            if (fcode == FetchOpcode::kSetTextureLOD ||
                fcode == FetchOpcode::kSetTextureGradientsHorz ||
                fcode == FetchOpcode::kSetTextureGradientsVert) {
              st.uses_tex_lod_grad = true;
            } else {
              BumpReg(st, top.GetDest());
              if (fcode == FetchOpcode::kTextureFetch ||
                  fcode == FetchOpcode::kGetTextureComputedLOD ||
                  fcode == FetchOpcode::kGetTextureWeights) {
                if (RegisterSampler(st, static_cast<uint8_t>(top.GetFetchConstantIndex()),
                                    top.GetDimension(), error) < 0) {
                  return false;
                }
                if (top.GetDimension() == FetchOpDimension::kCube) {
                  st.uses_cube_dir = true;
                }
                if (!is_vs && fcode == FetchOpcode::kTextureFetch) {
                  st.uses_tex_swiz = true;
                }
                if (top.IsRegisterLODUsed() || top.HasRegisterGradients()) {
                  st.uses_tex_lod_grad = true;
                }
              }
            }
          }
        } else {
          AluInstruction aop{};
          std::memcpy(&aop, ptr, sizeof(aop));
          TrackAluHelpers(aop, st);
          if (aop.IsExport()) {
            const uint32_t exp = aop.GetVectorDest();
            const bool any_write =
                (aop.GetVectorWriteMask() | aop.GetScalarWriteMask()) != 0u ||
                aop.IsScalarDestRelative();
            if (is_vs) {
              if (exp == static_cast<uint32_t>(ExportRegister::kVSPosition)) {
                st.writes_pos = true;
              } else if (exp <= 15u && any_write) {
                st.exported_vs_regs.insert(static_cast<uint8_t>(exp));
              }
            } else {
              if (exp == static_cast<uint32_t>(ExportRegister::kPSDepth) && any_write) {
                st.writes_depth = true;
              } else if (exp <= 3u && any_write) {
                st.written_color_mask |= (1u << exp);
              }
            }
          } else {
            if (aop.GetVectorWriteMask() != 0u) {
              BumpReg(st, aop.GetVectorDest());
            }
            if (aop.GetScalarWriteMask() != 0u) {
              BumpReg(st, aop.GetScalarDest());
            }
          }
        }
      }
    }
  }

  if (!loop_stack.empty()) {
    loops_are_structured = false;
  }
  st.use_structured_loops = has_any_loop && !has_general_flow && loops_are_structured;

  if (used_vf_slots.size() > kMaxVfetchBuffers) {
    error = "Exceeded maximum of 8 unique vertex fetch buffer slots";
    return false;
  }
  for (uint8_t slot : used_vf_slots) {
    const uint32_t host = static_cast<uint32_t>(st.vfetch_buffers.size());
    st.vfetch_buffers.push_back(XenosUsedVfetchBinding{slot, static_cast<uint8_t>(host)});
    st.vf_slot_to_host[slot] = host;
  }

  if (!is_vs) {
    const bool param_gen_bit = ((input.sq_program_cntl >> 18u) & 1u) != 0u;
    const uint8_t pg_pos = static_cast<uint8_t>((input.sq_context_misc >> 8u) & 0xFFu);
    if (param_gen_bit && pg_pos < st.num_regs && pg_pos < 16u) {
      st.uses_param_gen = true;
      st.param_gen_pos = pg_pos;
    }
  }

  // Build VS outputs / PS inputs and sorted unique semantic_ids.
  std::set<uint8_t> sem_set;
  if (is_vs) {
    std::vector<InterpInfo> avail_outputs;
    std::set<uint8_t> seen_regs;
    for (const XenosInterpolatorBinding& b : input.interpolators) {
      if (b.reg_index >= 16u || !seen_regs.insert(b.reg_index).second) {
        continue;
      }
      const uint8_t sem =
          input.force_positional_interp ? static_cast<uint8_t>(80u + b.reg_index) : b.semantic_id;
      avail_outputs.push_back(InterpInfo{b.reg_index, sem, b.comp_mask});
    }
    if (input.interpolators.empty() && (input.no_remap || input.force_positional_interp)) {
      const uint32_t exp_count = std::min<uint32_t>(((input.sq_program_cntl >> 20u) & 0xFu) + 1u, 16u);
      for (uint32_t r = 0; r < exp_count; ++r) {
        const uint8_t sem = static_cast<uint8_t>(80u + r);
        avail_outputs.push_back(InterpInfo{static_cast<uint8_t>(r), sem, 0xFu});
      }
    }
    if (input.filter_vs_to_ps_semantics) {
      // Emit SV_Position followed by the exact sorted PS semantic subset (mapping matching VS
      // exports, zero-initializing absent PS semantics, and dropping unconsumed VS exports).
      std::unordered_map<uint8_t, InterpInfo> sem_to_vs_out;
      for (const InterpInfo& info : avail_outputs) {
        sem_to_vs_out.try_emplace(info.semantic_id, info);
      }
      std::vector<uint8_t> req_sems = input.ps_required_semantics;
      std::sort(req_sems.begin(), req_sems.end());
      req_sems.erase(std::unique(req_sems.begin(), req_sems.end()), req_sems.end());
      for (uint8_t req : req_sems) {
        sem_set.insert(req);
        if (auto it = sem_to_vs_out.find(req); it != sem_to_vs_out.end()) {
          st.vs_outputs.push_back(it->second);
        } else {
          st.vs_extra_zeros.push_back(req);
        }
      }
    } else {
      for (const InterpInfo& info : avail_outputs) {
        st.vs_outputs.push_back(info);
        sem_set.insert(info.semantic_id);
      }
    }
  } else {
    std::set<uint8_t> seen_regs;
    for (const XenosInterpolatorBinding& b : input.interpolators) {
      if (b.reg_index >= 16u || (st.uses_param_gen && b.reg_index == st.param_gen_pos)) {
        continue;
      }
      if (!seen_regs.insert(b.reg_index).second) {
        continue;
      }
      const uint8_t sem =
          input.force_positional_interp ? static_cast<uint8_t>(80u + b.reg_index) : b.semantic_id;
      st.ps_inputs.push_back(InterpInfo{b.reg_index, sem, b.comp_mask});
      sem_set.insert(sem);
    }
    if (input.interpolators.empty() && (input.no_remap || input.force_positional_interp)) {
      const uint32_t max_in = std::min<uint32_t>(st.num_regs, 16u);
      for (uint32_t r = 0; r < max_in; ++r) {
        if (st.uses_param_gen && r == st.param_gen_pos) {
          continue;
        }
        const uint8_t sem = static_cast<uint8_t>(80u + r);
        st.ps_inputs.push_back(InterpInfo{static_cast<uint8_t>(r), sem, 0xFu});
        sem_set.insert(sem);
      }
    }
  }
  st.semantic_ids.assign(sem_set.begin(), sem_set.end());
  return true;
}

void EmitHelpers(std::ostringstream& ss, const PreScanState& st) {
  if (st.uses_xe_mul) {
    ss << "float xe_mul(float a, float b) {\n"
       << "  return (a == 0.0 || b == 0.0) ? 0.0 : (a * b);\n"
       << "}\n"
       << "float2 xe_mul2(float2 a, float2 b) {\n"
       << "  return ((a == 0.0) || (b == 0.0)) ? 0.0 : (a * b);\n"
       << "}\n"
       << "float3 xe_mul3(float3 a, float3 b) {\n"
       << "  return ((a == 0.0) || (b == 0.0)) ? 0.0 : (a * b);\n"
       << "}\n"
       << "float4 xe_mul4(float4 a, float4 b) {\n"
       << "  return ((a == 0.0) || (b == 0.0)) ? 0.0 : (a * b);\n"
       << "}\n";
  }
  if (st.uses_muls_prev2) {
    ss << "float xe_muls_prev2(float a, float b, float prev) {\n"
       << "  const float fmax = 3.402823466e+38;\n"
       << "  if (prev == -fmax || !isfinite(prev) || !isfinite(b) || b <= 0.0) return -fmax;\n"
       << "  return xe_mul(a, prev);\n"
       << "}\n";
  }
  if (st.uses_rcpc) {
    ss << "float xe_rcpc(float x) {\n"
       << "  float t = (x == 1.0) ? 1.0 : (1.0 / x);\n"
       << "  if (isinf(t)) return (t < 0.0) ? -3.402823466e+38 : 3.402823466e+38;\n"
       << "  return t;\n"
       << "}\n";
  }
  if (st.uses_rcpf) {
    ss << "float xe_rcpf(float x) {\n"
       << "  float t = (x == 1.0) ? 1.0 : (1.0 / x);\n"
       << "  return isinf(t) ? asfloat(asuint(t) & 0x80000000u) : t;\n"
       << "}\n";
  }
  if (st.uses_rsqc) {
    ss << "float xe_rsqc(float x) {\n"
       << "  float t = (x == 1.0) ? 1.0 : (1.0 / sqrt(x));\n"
       << "  if (isinf(t)) return (t < 0.0) ? -3.402823466e+38 : 3.402823466e+38;\n"
       << "  return t;\n"
       << "}\n";
  }
  if (st.uses_rsqf) {
    ss << "float xe_rsqf(float x) {\n"
       << "  float t = (x == 1.0) ? 1.0 : (1.0 / sqrt(x));\n"
       << "  return isinf(t) ? asfloat(asuint(t) & 0x80000000u) : t;\n"
       << "}\n";
  }
  if (st.uses_logc) {
    ss << "float xe_logc(float x) {\n"
       << "  float t = (x == 1.0) ? 0.0 : log2(x);\n"
       << "  return (t == asfloat(0xFF800000u)) ? -3.402823466e+38 : t;\n"
       << "}\n";
  }
  if (st.uses_cube_dir) {
    ss << "float3 xe_cube_dir(float sc, float tc, float face_f) {\n"
       << "  float s = sc * 2.0 - 3.0;\n"
       << "  float t = tc * 2.0 - 3.0;\n"
       << "  uint face = min((uint)max(face_f, 0.0), 5u);\n"
       << "  bool neg = (face & 1u) != 0u;\n"
       << "  uint axis = face >> 1u;\n"
       << "  float3 dir = float3(neg ? -s : s, -t, neg ? -1.0 : 1.0);\n"
       << "  if (axis == 0u) dir = float3(neg ? -1.0 : 1.0, -t, neg ? s : -s);\n"
       << "  else if (axis == 1u) dir = float3(s, neg ? -1.0 : 1.0, neg ? -t : t);\n"
       << "  return dir;\n"
       << "}\n";
  }
  if (st.uses_tex_swiz) {
    ss << "float4 xe_apply_border(float4 v, float3 uvc, uint bflags) {\n"
       << "  [branch] if ((bflags & 7u) == 0u) return v;\n"
       << "  bool oob = (((bflags & 1u) != 0u) && (uvc.x < 0.0 || uvc.x > 1.0)) ||\n"
       << "             (((bflags & 2u) != 0u) && (uvc.y < 0.0 || uvc.y > 1.0)) ||\n"
       << "             (((bflags & 4u) != 0u) && (uvc.z < 0.0 || uvc.z > 1.0));\n"
       << "  uint bc = (bflags >> 3u) & 3u;\n"
       << "  float4 col = (bc == 1u) ? float4(1.0, 1.0, 1.0, 1.0)\n"
       << "             : ((bc == 2u) ? float4(0.5, 0.0, 0.5, 0.0)\n"
       << "             : ((bc == 3u) ? float4(0.0, 0.5, 0.5, 0.0)\n"
       << "                           : float4(0.0, 0.0, 0.0, 0.0)));\n"
       << "  return oob ? col : v;\n"
       << "}\n"
       << "float xe_pwl_gamma_to_linear(float g) {\n"
       << "  float s = saturate(g);\n"
       << "  bool b1 = s >= (64.0 / 255.0);\n"
       << "  bool b2 = s >= (96.0 / 255.0);\n"
       << "  bool b3 = s >= (192.0 / 255.0);\n"
       << "  float sc = b3 ? (8.0 / 1024.0) : (b2 ? (4.0 / 1024.0) : (b1 ? (2.0 / 1024.0) : (1.0 / 1024.0)));\n"
       << "  float bi = b3 ? -1024.0 : (b2 ? -256.0 : (b1 ? -64.0 : 0.0));\n"
       << "  float v = s * (255.0 * 1024.0) * sc + bi;\n"
       << "  v += trunc(v * sc);\n"
       << "  return v * (1.0 / 1023.0);\n"
       << "}\n"
       << "float xe_apply_sign(float v, uint sgn, bool signed_int) {\n"
       << "  float b = v * 255.0;\n"
       << "  float s1 = (v >= 0.5) ? max((b - 256.0) / 127.0, -1.0) : (b / 127.0);\n"
       << "  float s2 = v * 2.0 - 1.0;\n"
       << "  float s3 = xe_pwl_gamma_to_linear(v);\n"
       << "  float r = (sgn == 3u) ? s3 : v;\n"
       << "  r = (sgn == 2u) ? s2 : r;\n"
       << "  r = (sgn == 1u && signed_int) ? s1 : r;\n"
       << "  return r;\n"
       << "}\n"
       << "float xe_sel_comp(float4 v, uint sel) {\n"
       << "  float r = (sel == 5u) ? 1.0 : 0.0;\n"
       << "  r = (sel == 3u) ? v.w : r;\n"
       << "  r = (sel == 2u) ? v.z : r;\n"
       << "  r = (sel == 1u) ? v.y : r;\n"
       << "  r = (sel == 0u) ? v.x : r;\n"
       << "  return r;\n"
       << "}\n"
       << "float4 xe_apply_tex_swiz(float4 v, uint4 swiz_pack) {\n"
       << "  float4 r = v;\n"
       << "  uint packed = swiz_pack.x;\n"
       << "  [branch] if ((packed & 0x100000u) != 0u) {\n"
       << "    float4 c = float4(\n"
       << "      xe_sel_comp(v, (packed >> 0u) & 7u),\n"
       << "      xe_sel_comp(v, (packed >> 3u) & 7u),\n"
       << "      xe_sel_comp(v, (packed >> 6u) & 7u),\n"
       << "      xe_sel_comp(v, (packed >> 9u) & 7u));\n"
       << "    r = c;\n"
       << "    [branch] if ((packed & 0xFF000u) != 0u) {\n"
       << "      bool signed_int = (packed & 0x200000u) != 0u;\n"
       << "      r = float4(\n"
       << "        xe_apply_sign(c.x, (packed >> 12u) & 3u, signed_int),\n"
       << "        xe_apply_sign(c.y, (packed >> 14u) & 3u, signed_int),\n"
       << "        xe_apply_sign(c.z, (packed >> 16u) & 3u, signed_int),\n"
       << "        xe_apply_sign(c.w, (packed >> 18u) & 3u, signed_int));\n"
       << "    }\n"
       << "  }\n"
       << "  [branch] if (swiz_pack.y != 0u) {\n"
       << "    r *= asfloat(swiz_pack.y);\n"
       << "  }\n"
       << "  return r;\n"
       << "}\n";
  }
  if (st.uses_bswap) {
    ss << "uint xe_bswap32(uint v, uint mode) {\n"
       << "  uint b16 = ((v & 0x00FF00FFu) << 8u) | ((v >> 8u) & 0x00FF00FFu);\n"
       << "  v = (mode == 1u || mode == 2u) ? b16 : v;\n"
       << "  return (mode >= 2u) ? ((v >> 16u) | (v << 16u)) : v;\n"
       << "}\n"
       << "float xe_unpack_bits(uint word, uint off, uint width, bool is_signed, bool is_int, uint rf_mode) {\n"
       << "  uint u = (word >> off) & ((1u << width) - 1u);\n"
       << "  if (is_signed) {\n"
       << "    int s = ((int)(u << (32u - width))) >> (32u - width);\n"
       << "    float f = (float)s;\n"
       << "    if (is_int) return f;\n"
       << "    if (rf_mode == 1u) {\n"
       << "      float z = 1.0 / (float)((1u << width) - 1u);\n"
       << "      return f * (2.0 * z) + z;\n"
       << "    }\n"
       << "    if (width > 2u) f /= (float)((1u << (width - 1u)) - 1u);\n"
       << "    return max(f, -1.0);\n"
       << "  }\n"
       << "  float fu = (float)u;\n"
       << "  if (is_int) return fu;\n"
       << "  return (width > 1u) ? (fu / (float)((1u << width) - 1u)) : fu;\n"
       << "}\n";
  }
  const auto has_fmt = [&](VertexFormat f) { return st.uses_vf_fmt[static_cast<uint32_t>(f)]; };
  if (has_fmt(VertexFormat::k_8_8_8_8)) {
    ss << "float4 xe_unpack_8_8_8_8(uint w, bool s, bool i, uint rf) {\n"
       << "  return float4(xe_unpack_bits(w, 0u, 8u, s, i, rf), xe_unpack_bits(w, 8u, 8u, s, i, rf),\n"
       << "                xe_unpack_bits(w, 16u, 8u, s, i, rf), xe_unpack_bits(w, 24u, 8u, s, i, rf));\n"
       << "}\n";
  }
  if (has_fmt(VertexFormat::k_2_10_10_10)) {
    ss << "float4 xe_unpack_2_10_10_10(uint w, bool s, bool i, uint rf) {\n"
       << "  return float4(xe_unpack_bits(w, 0u, 10u, s, i, rf), xe_unpack_bits(w, 10u, 10u, s, i, rf),\n"
       << "                xe_unpack_bits(w, 20u, 10u, s, i, rf), xe_unpack_bits(w, 30u, 2u, s, i, rf));\n"
       << "}\n";
  }
  if (has_fmt(VertexFormat::k_10_11_11)) {
    ss << "float4 xe_unpack_10_11_11(uint w, bool s, bool i, uint rf) {\n"
       << "  return float4(xe_unpack_bits(w, 0u, 11u, s, i, rf), xe_unpack_bits(w, 11u, 11u, s, i, rf),\n"
       << "                xe_unpack_bits(w, 22u, 10u, s, i, rf), 0.0);\n"
       << "}\n";
  }
  if (has_fmt(VertexFormat::k_11_11_10)) {
    ss << "float4 xe_unpack_11_11_10(uint w, bool s, bool i, uint rf) {\n"
       << "  return float4(xe_unpack_bits(w, 0u, 10u, s, i, rf), xe_unpack_bits(w, 10u, 11u, s, i, rf),\n"
       << "                xe_unpack_bits(w, 21u, 11u, s, i, rf), 0.0);\n"
       << "}\n";
  }
  if (has_fmt(VertexFormat::k_16_16)) {
    ss << "float4 xe_unpack_16_16(uint w, bool s, bool i, uint rf) {\n"
       << "  return float4(xe_unpack_bits(w, 0u, 16u, s, i, rf), xe_unpack_bits(w, 16u, 16u, s, i, rf), 0.0, 0.0);\n"
       << "}\n";
  }
  if (has_fmt(VertexFormat::k_16_16_16_16)) {
    ss << "float4 xe_unpack_16_16_16_16(uint w0, uint w1, bool s, bool i, uint rf) {\n"
       << "  return float4(xe_unpack_bits(w0, 0u, 16u, s, i, rf), xe_unpack_bits(w0, 16u, 16u, s, i, rf),\n"
       << "                xe_unpack_bits(w1, 0u, 16u, s, i, rf), xe_unpack_bits(w1, 16u, 16u, s, i, rf));\n"
       << "}\n";
  }
  if (has_fmt(VertexFormat::k_16_16_FLOAT) || has_fmt(VertexFormat::k_16_16_16_16_FLOAT)) {
    ss << "float xe_f16_to_f32(uint h) {\n"
       << "  uint u = h & 0xFFFFu;\n"
       << "  uint hi = ((u & 0x8000u) << 16u) | ((31u + 112u) << 23u) | ((u & 0x3FFu) << 13u);\n"
       << "  return ((u & 0x7C00u) == 0x7C00u) ? asfloat(hi) : f16tof32(u);\n"
       << "}\n";
  }
  if (has_fmt(VertexFormat::k_16_16_FLOAT)) {
    ss << "float4 xe_unpack_16_16_float(uint w) {\n"
       << "  return float4(xe_f16_to_f32(w & 0xFFFFu), xe_f16_to_f32(w >> 16u), 0.0, 0.0);\n"
       << "}\n";
  }
  if (has_fmt(VertexFormat::k_16_16_16_16_FLOAT)) {
    ss << "float4 xe_unpack_16_16_16_16_float(uint w0, uint w1) {\n"
       << "  return float4(xe_f16_to_f32(w0 & 0xFFFFu), xe_f16_to_f32(w0 >> 16u),\n"
       << "                xe_f16_to_f32(w1 & 0xFFFFu), xe_f16_to_f32(w1 >> 16u));\n"
       << "}\n";
  }
  if (has_fmt(VertexFormat::k_32) || has_fmt(VertexFormat::k_32_32) ||
      has_fmt(VertexFormat::k_32_32_32_32)) {
    ss << "float xe_unpack_32(uint w, bool s, bool i, uint rf) {\n"
       << "  if (s) {\n"
       << "    float f = (float)((int)w);\n"
       << "    if (i) return f;\n"
       << "    if (rf == 1u) return f * (1.0 / 2147483647.5) + (0.5 / 2147483647.5);\n"
       << "    return f * (1.0 / 2147483647.0);\n"
       << "  }\n"
       << "  float fu = (float)w;\n"
       << "  return i ? fu : (fu * (1.0 / 4294967295.0));\n"
       << "}\n";
  }
}

std::string FormatBoolCond(uint32_t bool_addr, bool want_true) {
  // Xenos bool constants span 0..127 (VS) and 128..255 (PS); each stage's cbuffer holds 4 uints.
  const uint32_t local = bool_addr & 127u;
  std::ostringstream s;
  s << "((bools[" << (local >> 5u) << "] >> " << (local & 31u) << "u) & 1u) "
    << (want_true ? "!= 0u" : "== 0u");
  return s.str();
}

std::string FormatRegIndex(uint32_t reg, bool rel, uint32_t num_regs) {
  if (!rel) {
    return std::to_string(std::min<uint32_t>(reg, num_regs - 1u));
  }
  std::ostringstream s;
  s << "clamp(" << reg << " + aL, 0, " << (num_regs - 1u) << ")";
  return s.str();
}

std::string FormatTempReg(uint32_t reg, bool rel, const PreScanState& st) {
  if (!st.uses_rel_temp) {
    return "r_" + std::to_string(std::min<uint32_t>(reg, st.num_regs - 1u));
  }
  return "r[" + FormatRegIndex(reg, rel, st.num_regs) + "]";
}

std::string FormatConstIndex(uint32_t reg, bool rel, bool use_a0, const PreScanState& st) {
  const uint32_t idx = reg & 0xFFu;
  if (!rel) {
    return std::to_string(st.remap_consts ? static_cast<uint32_t>(st.guest_to_packed[idx]) : idx);
  }
  std::ostringstream s;
  s << "clamp(" << idx << " + " << (use_a0 ? "a0" : "aL") << ", 0, 255)";
  return s.str();
}

std::string FormatSwizStr(uint32_t swiz, uint32_t count) {
  std::string s;
  for (uint32_t c = 0; c < count; ++c) {
    s.push_back(kCompChars[AluInstruction::GetSwizzledComponentIndex(swiz, c)]);
  }
  return s;
}

std::string FormatAluOperand(const AluInstruction& op,
                             size_t idx,
                             const PreScanState& st,
                             bool force_scalar_comp,
                             uint32_t scalar_comp_slot) {
  const bool is_temp = op.IsSrcTemp(idx);
  const uint32_t raw_reg = op.GetSrcReg(idx);
  std::string base;
  bool do_abs = false;
  if (is_temp) {
    const uint32_t ridx = AluInstruction::GetSrcTempReg(raw_reg);
    const bool rrel = AluInstruction::IsSrcTempRelative(raw_reg);
    do_abs = AluInstruction::IsSrcTempValueAbsolute(raw_reg);
    base = FormatTempReg(ridx, rrel, st);
  } else {
    const bool crel = op.IsSrcConstAddressed(idx);
    do_abs = op.HasAbsConstants();
    base = "c[" + FormatConstIndex(raw_reg, crel, op.IsConstAddressRegisterRelative(), st) + "]";
  }

  const uint32_t swiz = op.GetSrcSwizzle(idx);
  std::string val = base;
  if (force_scalar_comp) {
    val += ".";
    val.push_back(kCompChars[AluInstruction::GetSwizzledComponentIndex(swiz, scalar_comp_slot)]);
  } else if (swiz != 0u) {
    val += "." + FormatSwizStr(swiz, 4u);
  }

  // Apply abs before negate per Xenos operand modifier semantics.
  if (do_abs) {
    val = "abs(" + val + ")";
  }
  if (op.IsSrcNegated(idx)) {
    val = "-(" + val + ")";
  }
  return val;
}

std::string FormatVecExpr(const AluInstruction& op,
                          const PreScanState& st,
                          std::string& kill_pre,
                          std::string& side_eff) {
  const AluVectorOpcode vop = op.GetVectorOpcode();
  const std::string s0 = FormatAluOperand(op, 1, st, false, 0u);
  const std::string s1 = GetVecOpCount(vop) >= 2u ? FormatAluOperand(op, 2, st, false, 0u) : "";
  const std::string s2 = GetVecOpCount(vop) >= 3u ? FormatAluOperand(op, 3, st, false, 0u) : "";

  switch (vop) {
    case AluVectorOpcode::kAdd:
      return "(" + s0 + " + " + s1 + ")";
    case AluVectorOpcode::kMul:
      return "xe_mul4(" + s0 + ", " + s1 + ")";
    case AluVectorOpcode::kMad:
      return "(xe_mul4(" + s0 + ", " + s1 + ") + " + s2 + ")";
    case AluVectorOpcode::kMax:
      return "((" + s0 + " >= " + s1 + ") ? " + s0 + " : " + s1 + ")";
    case AluVectorOpcode::kMin:
      return "((" + s0 + " < " + s1 + ") ? " + s0 + " : " + s1 + ")";
    case AluVectorOpcode::kSeq:
      return "float4(" + s0 + " == " + s1 + ")";
    case AluVectorOpcode::kSgt:
      return "float4(" + s0 + " > " + s1 + ")";
    case AluVectorOpcode::kSge:
      return "float4(" + s0 + " >= " + s1 + ")";
    case AluVectorOpcode::kSne:
      return "float4(" + s0 + " != " + s1 + ")";
    case AluVectorOpcode::kFrc:
      return "frac(" + s0 + ")";
    case AluVectorOpcode::kTrunc:
      return "trunc(" + s0 + ")";
    case AluVectorOpcode::kFloor:
      return "floor(" + s0 + ")";
    case AluVectorOpcode::kCndEq:
      return "((" + s0 + " == 0.0) ? " + s1 + " : " + s2 + ")";
    case AluVectorOpcode::kCndGe:
      return "((" + s0 + " >= 0.0) ? " + s1 + " : " + s2 + ")";
    case AluVectorOpcode::kCndGt:
      return "((" + s0 + " > 0.0) ? " + s1 + " : " + s2 + ")";
    case AluVectorOpcode::kDp4:
      return "(dot(xe_mul4(" + s0 + ", " + s1 + "), float4(1.0, 1.0, 1.0, 1.0)).xxxx)";
    case AluVectorOpcode::kDp3:
      return "(dot(xe_mul3(" + s0 + ".xyz, " + s1 + ".xyz), float3(1.0, 1.0, 1.0)).xxxx)";
    case AluVectorOpcode::kDp2Add:
      return "((dot(xe_mul2(" + s0 + ".xy, " + s1 + ".xy), float2(1.0, 1.0)) + " + s2 +
             ".x).xxxx)";
    case AluVectorOpcode::kCube: {
      // operands[0] carries .zzxy: x=cube_z, z=cube_x, w=cube_y.
      std::ostringstream e;
      e << "(abs(" << s0 << ".x) >= abs(" << s0 << ".z) && abs(" << s0 << ".x) >= abs(" << s0
        << ".w) ? float4(-" << s0 << ".w, (" << s0 << ".x < 0.0 ? -" << s0 << ".z : " << s0
        << ".z), 2.0 * " << s0 << ".x, (" << s0 << ".x < 0.0 ? 5.0 : 4.0)) : (abs(" << s0
        << ".w) >= abs(" << s0 << ".z) ? float4((" << s0 << ".w < 0.0 ? -" << s0 << ".x : " << s0
        << ".x), " << s0 << ".z, 2.0 * " << s0 << ".w, (" << s0 << ".w < 0.0 ? 3.0 : 2.0)) "
        << ": float4(-" << s0 << ".w, (" << s0 << ".z < 0.0 ? " << s0 << ".x : -" << s0
        << ".x), 2.0 * " << s0 << ".z, (" << s0 << ".z < 0.0 ? 1.0 : 0.0))))";
      return e.str();
    }
    case AluVectorOpcode::kMax4:
      return "(max(max(" + s0 + ".x, " + s0 + ".y), max(" + s0 + ".z, " + s0 + ".w)).xxxx)";
    case AluVectorOpcode::kSetpEqPush:
    case AluVectorOpcode::kSetpNePush:
    case AluVectorOpcode::kSetpGtPush:
    case AluVectorOpcode::kSetpGePush: {
      const char* cmp = "==";
      if (vop == AluVectorOpcode::kSetpNePush) cmp = "!=";
      else if (vop == AluVectorOpcode::kSetpGtPush) cmp = ">";
      else if (vop == AluVectorOpcode::kSetpGePush) cmp = ">=";
      side_eff += "next_p0 = ((" + s0 + ".w == 0.0) && (" + s1 + ".w " + cmp + " 0.0)); ";
      side_eff += "has_next_p0 = true; ";
      return "(((" + s0 + ".x == 0.0) && (" + s1 + ".x " + cmp + " 0.0)) ? 0.0 : (" + s0 +
             ".x + 1.0)).xxxx";
    }
    case AluVectorOpcode::kKillEq:
    case AluVectorOpcode::kKillGt:
    case AluVectorOpcode::kKillGe:
    case AluVectorOpcode::kKillNe: {
      const char* cmp = "==";
      if (vop == AluVectorOpcode::kKillGt) cmp = ">";
      else if (vop == AluVectorOpcode::kKillGe) cmp = ">=";
      else if (vop == AluVectorOpcode::kKillNe) cmp = "!=";
      kill_pre += "bool vec_kill = any(" + s0 + " " + cmp + " " + s1 + "); ";
      return "(vec_kill ? 1.0 : 0.0).xxxx";
    }
    case AluVectorOpcode::kDst:
      return "float4(1.0, xe_mul(" + s0 + ".y, " + s1 + ".y), " + s0 + ".z, " + s1 + ".w)";
    case AluVectorOpcode::kMaxA:
      side_eff += "next_a0 = clamp((int)floor(" + s0 + ".w + 0.5), -256, 255); ";
      side_eff += "has_next_a0 = true; ";
      return "((" + s0 + " >= " + s1 + ") ? " + s0 + " : " + s1 + ")";
    default:
      return "float4(0.0, 0.0, 0.0, 0.0)";
  }
}

std::string FormatScaExpr(const AluInstruction& op,
                          const PreScanState& st,
                          std::string& kill_pre,
                          std::string& side_eff) {
  const AluScalarOpcode sop = op.GetScalarOpcode();
  if (sop == AluScalarOpcode::kRetainPrev) {
    return "ps";
  }
  if (sop == AluScalarOpcode::kSetpClr) {
    side_eff += "next_p0 = false; has_next_p0 = true; ";
    return "3.402823466e+38";
  }

  std::string a;
  std::string b;
  if (ScaOpIsConstReg(sop)) {
    const uint32_t swz = op.GetSrcSwizzle(3);
    const bool crel = op.IsSrcConstAddressed(3);
    a = "c[" + FormatConstIndex(op.GetSrcReg(3), crel, op.IsConstAddressRegisterRelative(), st) + "]." +
        kCompChars[AluInstruction::GetSwizzledComponentIndex(swz, 3u)];
    b = FormatTempReg(op.GetScalarConstRegOpSrcTempReg(), false, st) + "." +
        kCompChars[AluInstruction::GetSwizzledComponentIndex(swz, 0u)];
    if (op.HasAbsConstants()) {
      a = "abs(" + a + ")";
      b = "abs(" + b + ")";
    }
    if (op.IsSrcNegated(3)) {
      a = "-(" + a + ")";
      b = "-(" + b + ")";
    }
  } else {
    a = FormatAluOperand(op, 3, st, true, 3u);
    if (ScaOpUsesTwoComps(sop)) {
      b = FormatAluOperand(op, 3, st, true, 0u);
    }
  }

  switch (sop) {
    case AluScalarOpcode::kAdds:
    case AluScalarOpcode::kAddsc0:
    case AluScalarOpcode::kAddsc1:
      return "(" + a + " + " + b + ")";
    case AluScalarOpcode::kAddsPrev:
      return "(" + a + " + ps)";
    case AluScalarOpcode::kMuls:
    case AluScalarOpcode::kMulsc0:
    case AluScalarOpcode::kMulsc1:
      return "xe_mul(" + a + ", " + b + ")";
    case AluScalarOpcode::kMulsPrev:
      return "xe_mul(" + a + ", ps)";
    case AluScalarOpcode::kMulsPrev2:
      return "xe_muls_prev2(" + a + ", " + b + ", ps)";
    case AluScalarOpcode::kMaxs:
      return "((" + a + " >= " + b + ") ? " + a + " : " + b + ")";
    case AluScalarOpcode::kMins:
      return "((" + a + " < " + b + ") ? " + a + " : " + b + ")";
    case AluScalarOpcode::kSeqs:
      return "((" + a + " == 0.0) ? 1.0 : 0.0)";
    case AluScalarOpcode::kSgts:
      return "((" + a + " > 0.0) ? 1.0 : 0.0)";
    case AluScalarOpcode::kSges:
      return "((" + a + " >= 0.0) ? 1.0 : 0.0)";
    case AluScalarOpcode::kSnes:
      return "((" + a + " != 0.0) ? 1.0 : 0.0)";
    case AluScalarOpcode::kFrcs:
      return "frac(" + a + ")";
    case AluScalarOpcode::kTruncs:
      return "trunc(" + a + ")";
    case AluScalarOpcode::kFloors:
      return "floor(" + a + ")";
    case AluScalarOpcode::kExp:
      return "((" + a + " == 0.0) ? 1.0 : exp2(" + a + "))";
    case AluScalarOpcode::kLogc:
      return "xe_logc(" + a + ")";
    case AluScalarOpcode::kLog:
      return "((" + a + " == 1.0) ? 0.0 : log2(" + a + "))";
    case AluScalarOpcode::kRcpc:
      return "xe_rcpc(" + a + ")";
    case AluScalarOpcode::kRcpf:
      return "xe_rcpf(" + a + ")";
    case AluScalarOpcode::kRcp:
      return "((" + a + " == 1.0) ? 1.0 : (1.0 / " + a + "))";
    case AluScalarOpcode::kRsqc:
      return "xe_rsqc(" + a + ")";
    case AluScalarOpcode::kRsqf:
      return "xe_rsqf(" + a + ")";
    case AluScalarOpcode::kRsq:
      return "((" + a + " == 1.0) ? 1.0 : (1.0 / sqrt(" + a + ")))";
    case AluScalarOpcode::kMaxAs:
      side_eff += "next_a0 = clamp((int)floor(" + a + " + 0.5), -256, 255); has_next_a0 = true; ";
      return "((" + a + " >= " + b + ") ? " + a + " : " + b + ")";
    case AluScalarOpcode::kMaxAsf:
      side_eff += "next_a0 = clamp((int)floor(" + a + "), -256, 255); has_next_a0 = true; ";
      return "((" + a + " >= " + b + ") ? " + a + " : " + b + ")";
    case AluScalarOpcode::kSubs:
    case AluScalarOpcode::kSubsc0:
    case AluScalarOpcode::kSubsc1:
      return "(" + a + " - " + b + ")";
    case AluScalarOpcode::kSubsPrev:
      return "(" + a + " - ps)";
    case AluScalarOpcode::kSetpEq:
      side_eff += "next_p0 = (" + a + " == 0.0); has_next_p0 = true; ";
      return "((" + a + " == 0.0) ? 0.0 : 1.0)";
    case AluScalarOpcode::kSetpNe:
      side_eff += "next_p0 = (" + a + " != 0.0); has_next_p0 = true; ";
      return "((" + a + " != 0.0) ? 0.0 : 1.0)";
    case AluScalarOpcode::kSetpGt:
      side_eff += "next_p0 = (" + a + " > 0.0); has_next_p0 = true; ";
      return "((" + a + " > 0.0) ? 0.0 : 1.0)";
    case AluScalarOpcode::kSetpGe:
      side_eff += "next_p0 = (" + a + " >= 0.0); has_next_p0 = true; ";
      return "((" + a + " >= 0.0) ? 0.0 : 1.0)";
    case AluScalarOpcode::kSetpInv:
      side_eff += "next_p0 = (" + a + " == 1.0); has_next_p0 = true; ";
      return "((" + a + " == 1.0) ? 0.0 : ((" + a + " == 0.0) ? 1.0 : " + a + "))";
    case AluScalarOpcode::kSetpPop:
      side_eff += "next_p0 = (" + a + " - 1.0 <= 0.0); has_next_p0 = true; ";
      return "((" + a + " - 1.0 <= 0.0) ? 0.0 : (" + a + " - 1.0))";
    case AluScalarOpcode::kSetpRstr:
      side_eff += "next_p0 = (" + a + " == 0.0); has_next_p0 = true; ";
      return "((" + a + " == 0.0) ? 0.0 : " + a + ")";
    case AluScalarOpcode::kKillsEq:
      kill_pre += "bool sca_kill = (" + a + " == 0.0); ";
      return "(sca_kill ? 1.0 : 0.0)";
    case AluScalarOpcode::kKillsGt:
      kill_pre += "bool sca_kill = (" + a + " > 0.0); ";
      return "(sca_kill ? 1.0 : 0.0)";
    case AluScalarOpcode::kKillsGe:
      kill_pre += "bool sca_kill = (" + a + " >= 0.0); ";
      return "(sca_kill ? 1.0 : 0.0)";
    case AluScalarOpcode::kKillsNe:
      kill_pre += "bool sca_kill = (" + a + " != 0.0); ";
      return "(sca_kill ? 1.0 : 0.0)";
    case AluScalarOpcode::kKillsOne:
      kill_pre += "bool sca_kill = (" + a + " == 1.0); ";
      return "(sca_kill ? 1.0 : 0.0)";
    case AluScalarOpcode::kSqrt:
      return "sqrt(" + a + ")";
    case AluScalarOpcode::kSin:
      return "sin(" + a + ")";
    case AluScalarOpcode::kCos:
      return "cos(" + a + ")";
    default:
      return "0.0";
  }
}

std::string FormatExportTargetName(const PreScanState& st,
                                   bool is_vs,
                                   uint32_t exp_reg,
                                   bool& out_valid) {
  out_valid = true;
  if (is_vs) {
    if (exp_reg == static_cast<uint32_t>(ExportRegister::kVSPosition)) {
      return "oPos";
    }
    if (exp_reg <= 15u) {
      for (const InterpInfo& info : st.vs_outputs) {
        if (info.reg_index == exp_reg) {
          return "out_v.o_" + std::to_string(exp_reg);
        }
      }
    }
  } else {
    if (exp_reg == static_cast<uint32_t>(ExportRegister::kPSColor0)) {
      return "oC0";
    }
    if (exp_reg == static_cast<uint32_t>(ExportRegister::kPSDepth)) {
      return "oDepth";
    }
  }
  out_valid = false;
  return "";
}

void EmitAluInstruction(std::ostringstream& ss,
                        const std::string& indent,
                        const AluInstruction& op,
                        const PreScanState& st,
                        bool is_vs) {
  const AluVectorOpcode vop = op.GetVectorOpcode();
  const AluScalarOpcode sop = op.GetScalarOpcode();
  const uint32_t vmask = op.GetVectorWriteMask();
  const uint32_t smask = op.GetScalarWriteMask();
  const bool is_export = op.IsExport();
  const bool do_vec = (vmask != 0u) || VecOpChangesState(vop);
  const bool do_sca = (smask != 0u) || ScaOpUpdatesPs(sop);
  const bool do_zero_export = is_export && op.IsScalarDestRelative() && ((~(vmask | smask)) & 0xFu) != 0u;
  if (!do_vec && !do_sca && !do_zero_export) {
    return;
  }

  std::string inner = indent;
  if (op.IsPredicated()) {
    ss << indent << "if (" << (op.GetPredicateCondition() ? "p0" : "!p0") << ") {\n";
    inner += "  ";
  } else {
    ss << indent << "{\n";
    inner += "  ";
  }

  std::string kill_pre;
  std::string side_eff;
  const bool vec_kills = VecOpKillsPixel(vop);
  const bool sca_kills = ScaOpKillsPixel(sop);
  if (st.uses_p0) {
    ss << inner << "bool next_p0 = p0; bool has_next_p0 = false;\n";
  }
  if (st.uses_a0) {
    ss << inner << "int next_a0 = a0; bool has_next_a0 = false;\n";
  }

  // Evaluate kill predicates and both vector/scalar operands strictly from pre-write registers (Review Focus #2).
  std::string vec_expr;
  std::string sca_expr;
  if (do_vec) {
    vec_expr = FormatVecExpr(op, st, kill_pre, side_eff);
  }
  if (do_sca) {
    sca_expr = FormatScaExpr(op, st, kill_pre, side_eff);
  }
  if (!kill_pre.empty()) {
    ss << inner << kill_pre << "\n";
  }
  if (do_vec) {
    ss << inner << "float4 vec_res = "
       << (op.IsVectorClamped() ? ("saturate(" + vec_expr + ")") : vec_expr) << ";\n";
  }
  if (do_sca) {
    if (op.IsScalarClamped() && ScaOpUpdatesPs(sop)) {
      ss << inner << "float sca_raw = " << sca_expr << ";\n";
      ss << inner << "float sca_res = saturate(sca_raw);\n";
    } else {
      ss << inner << "float sca_res = "
         << (op.IsScalarClamped() ? ("saturate(" + sca_expr + ")") : sca_expr) << ";\n";
    }
  }
  if (!side_eff.empty()) {
    ss << inner << side_eff << "\n";
  }

  if (is_export) {
    bool valid_exp = false;
    const uint32_t exp_reg = op.GetVectorDest();
    const std::string target = FormatExportTargetName(st, is_vs, exp_reg, valid_exp);
    const bool is_depth = (!is_vs && exp_reg == static_cast<uint32_t>(ExportRegister::kPSDepth));
    if (valid_exp) {
      for (uint32_t c = 0; c < 4u; ++c) {
        if (is_depth && c > 0u) {
          break;
        }
        const bool vb = ((vmask >> c) & 1u) != 0u;
        const bool sb = ((smask >> c) & 1u) != 0u;
        const std::string lhs = is_depth ? target : (target + "." + kCompChars[c]);
        if (vb && sb) {
          ss << inner << lhs << " = 1.0;\n";
        } else if (vb) {
          ss << inner << lhs << " = vec_res." << kCompChars[c] << ";\n";
        } else if (sb) {
          ss << inner << lhs << " = sca_res;\n";
        } else if (op.IsScalarDestRelative()) {
          ss << inner << lhs << " = 0.0;\n";
        }
      }
    }
  } else {
    if (vmask != 0u) {
      const std::string dst = FormatTempReg(op.GetVectorDest(), op.IsVectorDestRelative(), st);
      const std::string ms = FormatMask(vmask);
      ss << inner << dst << "." << ms << " = vec_res." << ms << ";\n";
    }
    if (smask != 0u) {
      const std::string dst = FormatTempReg(op.GetScalarDest(), op.IsScalarDestRelative(), st);
      const std::string ms = FormatMask(smask);
      if (ms.size() == 1u) {
        ss << inner << dst << "." << ms << " = sca_res;\n";
      } else {
        ss << inner << dst << "." << ms << " = float" << ms.size() << "(sca_res";
        for (size_t i = 1; i < ms.size(); ++i) {
          ss << ", sca_res";
        }
        ss << ");\n";
      }
    }
  }

  if (ScaOpUpdatesPs(sop)) {
    ss << inner << "ps = " << (op.IsScalarClamped() ? "sca_raw" : "sca_res") << ";\n";
  }
  if (st.uses_p0) {
    ss << inner << "if (has_next_p0) p0 = next_p0;\n";
  }
  if (st.uses_a0) {
    ss << inner << "if (has_next_a0) a0 = next_a0;\n";
  }
  if (!is_vs && (vec_kills || sca_kills)) {
    if (vec_kills && sca_kills) {
      ss << inner << "if (vec_kill || sca_kill) discard;\n";
    } else if (vec_kills) {
      ss << inner << "if (vec_kill) discard;\n";
    } else {
      ss << inner << "if (sca_kill) discard;\n";
    }
  }
  ss << indent << "}\n";
}

void EmitVfetchInstruction(std::ostringstream& ss,
                           const std::string& indent,
                           const ResolvedVfetch& vf,
                           uint32_t instr_idx,
                           const PreScanState& st) {
  std::string inner = indent;
  if (vf.predicated) {
    ss << indent << "if (" << (vf.pred_cond ? "p0" : "!p0") << ") {\n";
    inner += "  ";
  } else {
    ss << indent << "{\n";
    inner += "  ";
  }

  const auto hit = st.vf_slot_to_host.find(static_cast<uint8_t>(vf.vf_slot));
  const uint32_t host = (hit != st.vf_slot_to_host.end()) ? hit->second : 0u;
  const bool emit_full_addr =
      !vf.is_mini && (vf.uses_memory || st.force_addr_instrs.count(instr_idx) != 0u);
  if (emit_full_addr) {
    if (vf.stride_dwords != 0u) {
      const std::string src_r =
          FormatTempReg(vf.src_reg, vf.src_rel, st) + "." + kCompChars[vf.src_swiz & 3u];
      ss << inner << "int vf_idx = (int)floor(" << src_r
         << (vf.is_index_rounded ? " + 0.5" : "") << ");\n";
      ss << inner << "vf_byte_addr = (int)vf_info[" << host << "].x + vf_idx * "
         << (vf.stride_dwords * 4u) << ";\n";
    } else {
      ss << inner << "vf_byte_addr = (int)vf_info[" << host << "].x;\n";
    }
  }

  if (!vf.uses_memory) {
    const std::string dst = FormatTempReg(vf.dst_reg, vf.dst_rel, st);
    for (uint32_t c = 0; c < 4u; ++c) {
      const FetchDestinationSwizzle sw = GetFetchDestinationComponentSwizzle(vf.dst_swiz, c);
      if (sw == FetchDestinationSwizzle::k0) {
        ss << inner << dst << "." << kCompChars[c] << " = 0.0;\n";
      } else if (sw == FetchDestinationSwizzle::k1) {
        ss << inner << dst << "." << kCompChars[c] << " = 1.0;\n";
      }
    }
    ss << indent << "}\n";
    return;
  }

  std::string base_addr_var = "vf_byte_addr";
  if (vf.is_mini && vf.recompute_local_addr) {
    if (vf.stride_dwords != 0u) {
      const std::string src_r =
          FormatTempReg(vf.src_reg, vf.src_rel, st) + "." + kCompChars[vf.src_swiz & 3u];
      ss << inner << "int vf_idx = (int)floor(" << src_r
         << (vf.is_index_rounded ? " + 0.5" : "") << ");\n";
      ss << inner << "int vf_local_base = (int)vf_info[" << host << "].x + vf_idx * "
         << (vf.stride_dwords * 4u) << ";\n";
    } else {
      ss << inner << "int vf_local_base = (int)vf_info[" << host << "].x;\n";
    }
    base_addr_var = "vf_local_base";
  }

  const int32_t off_bytes = vf.offset_dwords * 4;
  ss << inner << "int vf_off = " << base_addr_var;
  if (off_bytes > 0) {
    ss << " + " << off_bytes;
  } else if (off_bytes < 0) {
    ss << " - " << (-off_bytes);
  }
  ss << ";\n";

  const uint32_t nwords = FormatWordCount(vf.format);
  ss << inner << "uint vf_end = vf_info[" << host << "].x + vf_info[" << host << "].y;\n";
  ss << inner << "uint vf_em = vf_info[" << host << "].z;\n";
  for (uint32_t w = 0; w < nwords; ++w) {
    const uint32_t badd = w * 4u;
    ss << inner << "uint vf_w" << w << " = ((vf_off + " << static_cast<int>(badd)
       << " >= (int)vf_info[" << host << "].x) && ((uint)(vf_off + " << static_cast<int>(badd + 4u)
       << ") <= vf_end)) ? xe_bswap32(vb_" << host << ".Load(((uint)(vf_off + "
       << static_cast<int>(badd) << ")) & ~3u), vf_em) : 0u;\n";
  }

  const char* s_str = vf.is_signed ? "true" : "false";
  const char* i_str = vf.is_integer ? "true" : "false";
  const char* rf_str = (vf.rf_mode == SignedRepeatingFractionMode::kNoZero) ? "1u" : "0u";
  std::string raw_expr = "float4(0.0, 0.0, 0.0, 0.0)";
  switch (vf.format) {
    case VertexFormat::k_8_8_8_8:
      raw_expr = std::string("xe_unpack_8_8_8_8(vf_w0, ") + s_str + ", " + i_str + ", " + rf_str + ")";
      break;
    case VertexFormat::k_2_10_10_10:
      raw_expr = std::string("xe_unpack_2_10_10_10(vf_w0, ") + s_str + ", " + i_str + ", " + rf_str + ")";
      break;
    case VertexFormat::k_10_11_11:
      raw_expr = std::string("xe_unpack_10_11_11(vf_w0, ") + s_str + ", " + i_str + ", " + rf_str + ")";
      break;
    case VertexFormat::k_11_11_10:
      raw_expr = std::string("xe_unpack_11_11_10(vf_w0, ") + s_str + ", " + i_str + ", " + rf_str + ")";
      break;
    case VertexFormat::k_16_16:
      raw_expr = std::string("xe_unpack_16_16(vf_w0, ") + s_str + ", " + i_str + ", " + rf_str + ")";
      break;
    case VertexFormat::k_16_16_16_16:
      raw_expr = std::string("xe_unpack_16_16_16_16(vf_w0, vf_w1, ") + s_str + ", " + i_str + ", " + rf_str + ")";
      break;
    case VertexFormat::k_16_16_FLOAT:
      raw_expr = "xe_unpack_16_16_float(vf_w0)";
      break;
    case VertexFormat::k_16_16_16_16_FLOAT:
      raw_expr = "xe_unpack_16_16_16_16_float(vf_w0, vf_w1)";
      break;
    case VertexFormat::k_32:
      raw_expr = std::string("float4(xe_unpack_32(vf_w0, ") + s_str + ", " + i_str + ", " + rf_str + "), 0.0, 0.0, 0.0)";
      break;
    case VertexFormat::k_32_32:
      raw_expr = std::string("float4(xe_unpack_32(vf_w0, ") + s_str + ", " + i_str + ", " + rf_str + "), xe_unpack_32(vf_w1, " + s_str + ", " + i_str + ", " + rf_str + "), 0.0, 0.0)";
      break;
    case VertexFormat::k_32_32_32_32:
      raw_expr = std::string("float4(xe_unpack_32(vf_w0, ") + s_str + ", " + i_str + ", " + rf_str + "), xe_unpack_32(vf_w1, " + s_str + ", " + i_str + ", " + rf_str + "), xe_unpack_32(vf_w2, " + s_str + ", " + i_str + ", " + rf_str + "), xe_unpack_32(vf_w3, " + s_str + ", " + i_str + ", " + rf_str + "))";
      break;
    case VertexFormat::k_32_FLOAT:
      raw_expr = "float4(asfloat(vf_w0), 0.0, 0.0, 0.0)";
      break;
    case VertexFormat::k_32_32_FLOAT:
      raw_expr = "float4(asfloat(vf_w0), asfloat(vf_w1), 0.0, 0.0)";
      break;
    case VertexFormat::k_32_32_32_FLOAT:
      raw_expr = "float4(asfloat(vf_w0), asfloat(vf_w1), asfloat(vf_w2), 0.0)";
      break;
    case VertexFormat::k_32_32_32_32_FLOAT:
      raw_expr = "float4(asfloat(vf_w0), asfloat(vf_w1), asfloat(vf_w2), asfloat(vf_w3))";
      break;
    default:
      break;
  }
  ss << inner << "float4 vf_raw = " << raw_expr << ";\n";
  if (vf.exp_adjust != 0) {
    ss << inner << "vf_raw *= ldexp(1.0, " << vf.exp_adjust << ");\n";
  }

  // Write dst components simultaneously via float4(...) when full mask, else masked.
  const std::string dst = FormatTempReg(vf.dst_reg, vf.dst_rel, st);
  uint32_t write_mask = 0u;
  std::string comps[4];
  for (uint32_t c = 0; c < 4u; ++c) {
    const FetchDestinationSwizzle sw = GetFetchDestinationComponentSwizzle(vf.dst_swiz, c);
    if (sw == FetchDestinationSwizzle::kKeep) {
      continue;
    }
    write_mask |= (1u << c);
    if (sw == FetchDestinationSwizzle::k0) {
      comps[c] = "0.0";
    } else if (sw == FetchDestinationSwizzle::k1) {
      comps[c] = "1.0";
    } else {
      comps[c] = std::string("vf_raw.") + kCompChars[static_cast<uint32_t>(sw) & 3u];
    }
  }
  if (write_mask == 0xFu) {
    ss << inner << dst << " = float4(" << comps[0] << ", " << comps[1] << ", " << comps[2] << ", "
       << comps[3] << ");\n";
  } else if (write_mask != 0u) {
    std::string lhs_mask = FormatMask(write_mask);
    std::ostringstream vals;
    uint32_t emitted = 0u;
    for (uint32_t c = 0; c < 4u; ++c) {
      if ((write_mask & (1u << c)) == 0u) {
        continue;
      }
      if (emitted++ > 0u) vals << ", ";
      vals << comps[c];
    }
    if (emitted == 1u) {
      ss << inner << dst << "." << lhs_mask << " = " << vals.str() << ";\n";
    } else {
      ss << inner << dst << "." << lhs_mask << " = float" << emitted << "(" << vals.str() << ");\n";
    }
  }
  ss << indent << "}\n";
}

void EmitTfetchInstruction(std::ostringstream& ss,
                           const std::string& indent,
                           const TextureFetchInstruction& top,
                           const PreScanState& st,
                           bool is_vs,
                           bool in_dynamic_loop) {
  std::string inner = indent;
  if (top.IsPredicated()) {
    ss << indent << "if (" << (top.GetPredicateCondition() ? "p0" : "!p0") << ") {\n";
    inner += "  ";
  } else {
    ss << indent << "{\n";
    inner += "  ";
  }

  const FetchOpcode fcode = top.GetOpcode();
  const uint32_t src_swz = top.GetSrcSwizzle();
  const std::string src_reg = FormatTempReg(top.GetSrcReg(), top.IsSrcRelative(), st);
  const std::string sc_x = src_reg + "." + kCompChars[src_swz & 3u];
  const std::string sc_y = src_reg + "." + kCompChars[(src_swz >> 2u) & 3u];
  const std::string sc_z = src_reg + "." + kCompChars[(src_swz >> 4u) & 3u];

  if (fcode == FetchOpcode::kSetTextureLOD) {
    ss << inner << "tex_lod = " << sc_x << ";\n" << indent << "}\n";
    return;
  }
  if (fcode == FetchOpcode::kSetTextureGradientsHorz) {
    ss << inner << "tex_grad_h = float3(" << sc_x << ", " << sc_y << ", " << sc_z << ");\n"
       << indent << "}\n";
    return;
  }
  if (fcode == FetchOpcode::kSetTextureGradientsVert) {
    ss << inner << "tex_grad_v = float3(" << sc_x << ", " << sc_y << ", " << sc_z << ");\n"
       << indent << "}\n";
    return;
  }

  const auto store_dst = [&](const std::string& val_name) {
    const std::string dst = FormatTempReg(top.GetDest(), top.IsDestRelative(), st);
    for (uint32_t c = 0; c < 4u; ++c) {
      const FetchDestinationSwizzle sw = GetFetchDestinationComponentSwizzle(top.GetDestSwizzle(), c);
      if (sw == FetchDestinationSwizzle::kKeep) continue;
      ss << inner << dst << "." << kCompChars[c] << " = ";
      if (sw == FetchDestinationSwizzle::k0) ss << "0.0;\n";
      else if (sw == FetchDestinationSwizzle::k1) ss << "1.0;\n";
      else ss << val_name << "." << kCompChars[static_cast<uint32_t>(sw) & 3u] << ";\n";
    }
  };

  if (fcode == FetchOpcode::kGetTextureGradients) {
    if (is_vs || in_dynamic_loop) {
      ss << inner << "float4 tf_res = float4(0.0, 0.0, 0.0, 0.0);\n";
    } else {
      ss << inner << "float2 gx = ddx_coarse(float2(" << sc_x << ", " << sc_y << "));\n";
      ss << inner << "float2 gy = ddy_coarse(float2(" << sc_x << ", " << sc_y << "));\n";
      ss << inner << "float4 tf_res = float4(gx.x, gy.x, gx.y, gy.y);\n";
    }
    store_dst("tf_res");
    ss << indent << "}\n";
    return;
  }
  if (fcode == FetchOpcode::kGetTextureBorderColorFrac) {
    ss << inner << "float4 tf_res = float4(0.0, 0.0, 0.0, 0.0);\n";
    store_dst("tf_res");
    ss << indent << "}\n";
    return;
  }

  const FetchOpDimension dim = top.GetDimension();
  const uint8_t ndim = NormalizeSamplerDim(dim);
  const uint8_t key = static_cast<uint8_t>((top.GetFetchConstantIndex() << 2u) |
                                           ((ndim == 0u ? 1u : ndim) & 3u));
  const auto sit = st.sampler_key_to_host.find(key);
  const uint32_t host = (sit != st.sampler_key_to_host.end()) ? sit->second : 0u;
  const std::string dims_var = "tex_dims[" + std::to_string(host) + "]";
  const std::string swiz_var = "tex_swiz[" + std::to_string(host) + "]";
  const std::string tex_var = "tex_" + std::to_string(host);
  const std::string smp_var = "smp_" + std::to_string(host);

  ss << inner << "float3 tc = float3(" << sc_x << ", "
     << (dim == FetchOpDimension::k1D ? "0.0" : sc_y) << ", "
     << ((dim == FetchOpDimension::k3DOrStacked || dim == FetchOpDimension::kCube) ? sc_z : "0.0")
     << ");\n";

  const float ox = top.GetOffsetX();
  const float oy = top.GetOffsetY();
  const float oz = top.GetOffsetZ();
  if (dim == FetchOpDimension::kCube) {
    if (!is_vs) {
      if (top.HasUnnormalizedCoordinates()) {
        if (ox != 0.0f || oy != 0.0f) {
          ss << inner << "tc.xy = (tc.xy + float2(" << FormatFloat(ox) << ", " << FormatFloat(oy)
             << ")) * " << dims_var << ".xy;\n";
        } else {
          ss << inner << "tc.xy *= " << dims_var << ".xy;\n";
        }
      } else if (ox != 0.0f || oy != 0.0f) {
        ss << inner << "tc.xy += float2(" << FormatFloat(ox) << ", " << FormatFloat(oy) << ") * "
           << dims_var << ".xy;\n";
      }
    }
    ss << inner << "float3 uv = xe_cube_dir(tc.x, tc.y, tc.z + " << FormatFloat(oz) << ");\n";
  } else if (dim == FetchOpDimension::k3DOrStacked) {
    if (!is_vs) {
      if (top.HasUnnormalizedCoordinates()) {
        ss << inner << "tc.xyz = (tc.xyz + float3(" << FormatFloat(ox) << ", " << FormatFloat(oy)
           << ", " << FormatFloat(oz) << ")) * " << dims_var << ".xyz;\n";
      } else if (ox != 0.0f || oy != 0.0f || oz != 0.0f) {
        ss << inner << "tc.xyz += float3(" << FormatFloat(ox) << ", " << FormatFloat(oy) << ", "
           << FormatFloat(oz) << ") * " << dims_var << ".xyz;\n";
      }
    }
    ss << inner << "float3 uv = tc.xyz;\n";
  } else {
    if (!is_vs) {
      if (top.HasUnnormalizedCoordinates()) {
        ss << inner << "tc.xy = (tc.xy + float2(" << FormatFloat(ox) << ", " << FormatFloat(oy)
           << ")) * " << dims_var << ".xy;\n";
      } else if (ox != 0.0f || oy != 0.0f) {
        ss << inner << "tc.xy += float2(" << FormatFloat(ox) << ", " << FormatFloat(oy) << ") * "
           << dims_var << ".xy;\n";
      }
    }
    ss << inner << "float2 uv = tc.xy;\n";
  }

  if (fcode == FetchOpcode::kGetTextureComputedLOD) {
    if (is_vs || in_dynamic_loop) {
      ss << inner << "float4 tf_res = float4(0.0, 0.0, 0.0, 0.0);\n";
    } else {
      ss << inner << "float tf_l = " << tex_var << ".CalculateLevelOfDetailUnclamped(" << smp_var
         << ", uv);\n";
      ss << inner << "float4 tf_res = float4(tf_l, 0.0, 0.0, 0.0);\n";
    }
    store_dst("tf_res");
    ss << indent << "}\n";
    return;
  }
  if (fcode == FetchOpcode::kGetTextureWeights) {
    if (is_vs) {
      ss << inner << "float4 tf_res = float4(0.0, 0.0, 0.0, 0.0);\n";
    } else if (dim == FetchOpDimension::k3DOrStacked) {
      ss << inner << "float3 tw = frac(uv / max(" << dims_var << ".xyz, 1e-6) - 0.5);\n";
      ss << inner << "float4 tf_res = float4(tw.x, tw.y, tw.z, 0.0);\n";
    } else if (dim == FetchOpDimension::kCube) {
      ss << inner << "float2 tw = frac(tc.xy / max(" << dims_var << ".xy, 1e-6) - 0.5);\n";
      ss << inner << "float4 tf_res = float4(tw.x, tw.y, 0.0, 0.0);\n";
    } else {
      ss << inner << "float2 tw = frac(uv.xy / max(" << dims_var << ".xy, 1e-6) - 0.5);\n";
      ss << inner << "float4 tf_res = float4(tw.x, tw.y, 0.0, 0.0);\n";
    }
    store_dst("tf_res");
    ss << indent << "}\n";
    return;
  }

  const float instr_bias = top.GetLODBias();
  const std::string bias_expr =
      is_vs ? FormatFloat(instr_bias)
            : ((instr_bias != 0.0f) ? ("(" + dims_var + ".w + " + FormatFloat(instr_bias) + ")")
                                    : (dims_var + ".w"));
  const bool is_3c = (dim == FetchOpDimension::k3DOrStacked || dim == FetchOpDimension::kCube);
  std::string sample_expr;
  if (top.HasRegisterGradients()) {
    const char* gsw = is_3c ? ".xyz" : ".xy";
    ss << inner << "float gscale = exp2(" << bias_expr << ");\n";
    sample_expr = tex_var + ".SampleGrad(" + smp_var + ", uv, tex_grad_h" + gsw +
                  " * gscale, tex_grad_v" + gsw + " * gscale)";
  } else if (top.IsRegisterLODUsed()) {
    sample_expr = tex_var + ".SampleLevel(" + smp_var + ", uv, tex_lod + " + bias_expr + ")";
  } else if (is_vs || in_dynamic_loop) {
    // Avoid FXC X3570 (gradient instruction inside varying loop) and VS Sample restrictions.
    sample_expr = tex_var + ".SampleLevel(" + smp_var + ", uv, " + bias_expr + ")";
  } else {
    sample_expr = tex_var + ".SampleBias(" + smp_var + ", uv, " + bias_expr + ")";
  }

  if (is_vs) {
    ss << inner << "float4 tf_res = " << sample_expr << ";\n";
  } else if (dim == FetchOpDimension::kCube) {
    ss << inner << "float4 tf_res = xe_apply_tex_swiz(" << sample_expr << ", " << swiz_var
       << ");\n";
  } else if (dim == FetchOpDimension::k3DOrStacked) {
    ss << inner << "float4 tf_res = xe_apply_tex_swiz(xe_apply_border(" << sample_expr
       << ", uv, " << swiz_var << ".z), " << swiz_var << ");\n";
  } else if (dim == FetchOpDimension::k1D) {
    ss << inner << "float4 tf_res = xe_apply_tex_swiz(xe_apply_border(" << sample_expr
       << ", float3(uv.x, 0.0, 0.0), " << swiz_var << ".z), " << swiz_var << ");\n";
  } else {
    ss << inner << "float4 tf_res = xe_apply_tex_swiz(xe_apply_border(" << sample_expr
       << ", float3(uv.x, uv.y, 0.0), " << swiz_var << ".z), " << swiz_var << ");\n";
  }
  store_dst("tf_res");
  ss << indent << "}\n";
}

void EmitExecBody(std::ostringstream& ss,
                  const std::string& indent,
                  const XenosShaderTranslateInput& input,
                  const std::unordered_map<uint32_t, const XenosVfetchPatchSlot*>& patch_map,
                  const PreScanState& st,
                  uint32_t exec_addr,
                  uint32_t exec_count,
                  uint32_t seq,
                  RawVfetchState& prev_full,
                  bool in_dynamic_loop) {
  const bool is_vs = (input.stage == XenosShaderStage::kVertex);
  for (uint32_t k = 0; k < exec_count; ++k, seq >>= 2u) {
    const uint32_t instr_idx = exec_addr + k;
    const uint32_t* ptr = input.host_ucode_dwords + static_cast<size_t>(instr_idx) * 3u;
    if ((seq & 1u) != 0u) {
      FetchInstruction fop{};
      std::memcpy(&fop, ptr, sizeof(fop));
      if (fop.GetOpcode() == FetchOpcode::kVertexFetch) {
        const uint32_t body_idx = instr_idx >= st.cf_pair_bound ? (instr_idx - st.cf_pair_bound) : 0u;
        const ResolvedVfetch vf =
            ResolveVertexFetch(fop.GetVertexFetch(), instr_idx, body_idx, patch_map,
                               input.vertex_decl, input.override_stream0_stride_dwords, prev_full);
        EmitVfetchInstruction(ss, indent, vf, instr_idx, st);
      } else {
        EmitTfetchInstruction(ss, indent, fop.GetTextureFetch(), st, is_vs, in_dynamic_loop);
      }
    } else {
      AluInstruction aop{};
      std::memcpy(&aop, ptr, sizeof(aop));
      EmitAluInstruction(ss, indent, aop, st, is_vs);
    }
  }
}

std::string FormatExecCond(const ControlFlowInstruction& cf, bool& out_has_cond) {
  const ControlFlowOpcode op = cf.GetOpcode();
  if (op == ControlFlowOpcode::kCondExec || op == ControlFlowOpcode::kCondExecEnd ||
      op == ControlFlowOpcode::kCondExecPredClean ||
      op == ControlFlowOpcode::kCondExecPredCleanEnd) {
    out_has_cond = true;
    return FormatBoolCond(cf.cond_exec.GetBoolAddress(), cf.cond_exec.GetCondition());
  }
  if (op == ControlFlowOpcode::kCondExecPred || op == ControlFlowOpcode::kCondExecPredEnd) {
    out_has_cond = true;
    return cf.cond_exec_pred.GetCondition() ? "p0" : "!p0";
  }
  out_has_cond = false;
  return "";
}

bool SameRawVfetchState(const RawVfetchState& a, const RawVfetchState& b) {
  return a.valid == b.valid && a.instr_idx == b.instr_idx && a.has_memory == b.has_memory &&
         a.vf_slot == b.vf_slot && a.src_reg == b.src_reg && a.src_rel == b.src_rel &&
         a.src_swiz == b.src_swiz && a.is_index_rounded == b.is_index_rounded &&
         a.stride_dwords == b.stride_dwords;
}

bool IsIgnorableCfOpcode(ControlFlowOpcode op) {
  return op == ControlFlowOpcode::kNop || op == ControlFlowOpcode::kAlloc ||
         op == ControlFlowOpcode::kMarkVSFetchDone;
}

template <typename CfInst>
std::string FormatCfBranchCond(const CfInst& inst) {
  if (inst.IsUnconditional()) {
    return "true";
  }
  if (inst.IsPredicated()) {
    return inst.GetCondition() ? "p0" : "!p0";
  }
  return FormatBoolCond(inst.GetBoolAddress(), inst.GetCondition());
}

bool FindSubroutineEnd(const std::vector<ControlFlowInstruction>& cfs,
                       uint32_t callee,
                       uint32_t& out_sub_end,
                       bool& out_has_early_return) {
  out_sub_end = 0u;
  out_has_early_return = false;
  const uint32_t cf_count = static_cast<uint32_t>(cfs.size());
  if (callee >= cf_count) {
    return false;
  }
  uint32_t loop_nesting = 0u;
  uint32_t max_target = callee;
  for (uint32_t idx = callee; idx < cf_count; ++idx) {
    const ControlFlowInstruction& cf = cfs[idx];
    const ControlFlowOpcode op = cf.GetOpcode();
    if (op == ControlFlowOpcode::kLoopStart) {
      const uint32_t skip = cf.loop_start.GetAddress();
      if (skip <= idx || skip > cf_count) {
        return false;
      }
      ++loop_nesting;
      if (skip > max_target) {
        max_target = skip;
      }
    } else if (op == ControlFlowOpcode::kLoopEnd) {
      if (loop_nesting == 0u) {
        return false;
      }
      --loop_nesting;
    } else if (op == ControlFlowOpcode::kCondJmp) {
      const uint32_t target = cf.cond_jmp.GetAddress();
      if (target <= idx || target > cf_count) {
        return false;
      }
      if (target > max_target) {
        max_target = target;
      }
    } else if (op == ControlFlowOpcode::kReturn) {
      if (loop_nesting > 0u) {
        return false;
      }
      if (idx < max_target) {
        out_has_early_return = true;
      } else {
        out_sub_end = idx;
        return true;
      }
    }
  }
  return false;
}

struct StructuredCfContext {
  const XenosShaderTranslateInput& input;
  const std::unordered_map<uint32_t, const XenosVfetchPatchSlot*>& patch_map;
  const PreScanState& st;
  const std::vector<ControlFlowInstruction>& cfs;
  uint32_t emitted_nodes = 0u;
  uint32_t next_loop_uid = 0u;
  bool uses_early_exit = false;
  std::vector<uint32_t> call_stack_targets;
};

bool TryEmitStructuredCfRange(StructuredCfContext& ctx,
                              uint32_t start,
                              uint32_t end,
                              const std::string& ind,
                              uint32_t total_loop_depth,
                              uint32_t sub_loop_depth,
                              bool in_varying_branch,
                              uint32_t active_loop_break_target,
                              bool in_subroutine,
                              uint32_t call_depth,
                              uint32_t branch_depth,
                              RawVfetchState& prev_full,
                              bool& out_any_exit,
                              bool& out_pred_exit,
                              std::ostringstream& out) {
  const uint32_t cf_count = static_cast<uint32_t>(ctx.cfs.size());
  if (total_loop_depth > 4u || call_depth > 4u || ctx.emitted_nodes > 512u ||
      start > end || end > cf_count) {
    return false;
  }

  uint32_t pos = start;
  while (pos < end) {
    if (++ctx.emitted_nodes > 512u) {
      return false;
    }
    const bool cur_varying = in_varying_branch || out_pred_exit;
    const ControlFlowInstruction& cf = ctx.cfs[pos];
    const ControlFlowOpcode op = cf.GetOpcode();
    if (IsIgnorableCfOpcode(op)) {
      ++pos;
      continue;
    }

    uint32_t exec_addr = 0u;
    uint32_t exec_count = 0u;
    uint32_t seq = 0u;
    bool is_end = false;
    if (ExtractExecFields(cf, exec_addr, exec_count, seq, is_end)) {
      const bool is_pred = (op == ControlFlowOpcode::kCondExecPred ||
                            op == ControlFlowOpcode::kCondExecPredEnd);
      const bool in_dyn = (total_loop_depth > 0u || cur_varying || is_pred);
      bool has_cond = false;
      const std::string cond = FormatExecCond(cf, has_cond);
      if (is_end) {
        if (in_subroutine || total_loop_depth > 0u) {
          return false;
        }
        if (has_cond) {
          const RawVfetchState saved_prev = prev_full;
          RawVfetchState cond_prev = saved_prev;
          out << ind << "if (" << cond << ") {\n";
          EmitExecBody(out, ind + "  ", ctx.input, ctx.patch_map, ctx.st, exec_addr, exec_count,
                       seq, cond_prev, in_dyn);
          out << ind << "  break;\n";
          out << ind << "}\n";
          prev_full = saved_prev;
          ctx.uses_early_exit = true;
          out_any_exit = true;
          if (is_pred || cur_varying) {
            out_pred_exit = true;
          }
          ++pos;
          continue;
        }
        EmitExecBody(out, ind, ctx.input, ctx.patch_map, ctx.st, exec_addr, exec_count, seq,
                     prev_full, in_dyn);
        if (branch_depth > 0u) {
          out << ind << "break;\n";
          ctx.uses_early_exit = true;
          out_any_exit = true;
          if (cur_varying) {
            out_pred_exit = true;
          }
        }
        pos = end;
        continue;
      }

      if (has_cond) {
        const RawVfetchState saved_prev = prev_full;
        RawVfetchState cond_prev = saved_prev;
        out << ind << "if (" << cond << ") {\n";
        EmitExecBody(out, ind + "  ", ctx.input, ctx.patch_map, ctx.st, exec_addr, exec_count, seq,
                     cond_prev, in_dyn);
        out << ind << "}\n";
        if (!SameRawVfetchState(cond_prev, saved_prev)) {
          prev_full = RawVfetchState{};
        }
      } else {
        EmitExecBody(out, ind, ctx.input, ctx.patch_map, ctx.st, exec_addr, exec_count, seq,
                     prev_full, in_dyn);
      }
      ++pos;
      continue;
    }

    if (op == ControlFlowOpcode::kLoopStart) {
      if (total_loop_depth >= 4u) {
        return false;
      }
      const uint32_t skip = cf.loop_start.GetAddress();
      if (skip == 0u || skip > end) {
        return false;
      }
      const uint32_t le = skip - 1u;
      if (le <= pos || le >= end) {
        return false;
      }
      if (ctx.cfs[le].GetOpcode() != ControlFlowOpcode::kLoopEnd ||
          ctx.cfs[le].loop_end.GetLoopID() != cf.loop_start.GetLoopID()) {
        return false;
      }
      const uint32_t body = ctx.cfs[le].loop_end.GetAddress();
      if (body <= pos || body > le) {
        return false;
      }
      for (uint32_t p = pos + 1u; p < body; ++p) {
        if (!IsIgnorableCfOpcode(ctx.cfs[p].GetOpcode())) {
          return false;
        }
      }

      // Xenos loop constants span 0..15 (VS) and 16..31 (PS); each stage holds 16 (4 uint4).
      const uint32_t lid = cf.loop_start.GetLoopID() & 15u;
      const std::string tag = std::to_string(ctx.next_loop_uid++);
      out << ind << "{\n"
          << ind << "  uint lc_" << tag << " = loops[" << (lid >> 2u) << "][" << (lid & 3u)
          << "];\n"
          << ind << "  uint lcnt_" << tag << " = lc_" << tag << " & 0xFFu;\n"
          << ind << "  int lstep_" << tag << " = ((int)(lc_" << tag << " << 8u)) >> 24;\n"
          << ind << "  int saved_aL_" << tag << " = aL;\n"
          << ind << "  if (lcnt_" << tag << " > 0u) {\n";
      if (!cf.loop_start.IsRepeat()) {
        out << ind << "    aL = (int)((lc_" << tag << " >> 8u) & 0xFFu);\n";
      }
      out << ind << "    [loop] for (uint li_" << tag << " = 0u; li_" << tag << " < lcnt_" << tag
          << "; ++li_" << tag << ") {\n";

      const RawVfetchState saved_prev = prev_full;
      RawVfetchState body_prev = saved_prev;
      bool body_any_exit = false;
      bool body_pred_exit = false;
      if (!TryEmitStructuredCfRange(ctx, body, le, ind + "      ", total_loop_depth + 1u,
                                    sub_loop_depth + 1u, true, skip, in_subroutine, call_depth,
                                    branch_depth, body_prev, body_any_exit, body_pred_exit, out)) {
        return false;
      }
      if (ctx.cfs[le].loop_end.IsPredicatedBreak()) {
        out << ind << "      if (" << (ctx.cfs[le].loop_end.GetCondition() ? "p0" : "!p0")
            << ") break;\n";
      }
      out << ind << "      aL += lstep_" << tag << ";\n"
          << ind << "    }\n"
          << ind << "    aL = saved_aL_" << tag << ";\n"
          << ind << "  }\n"
          << ind << "}\n";
      if (!SameRawVfetchState(body_prev, saved_prev)) {
        prev_full = RawVfetchState{};
      }
      pos = skip;
      continue;
    }

    if (op == ControlFlowOpcode::kCondJmp) {
      const uint32_t target = cf.cond_jmp.GetAddress();
      // Check loop break before `target > end` because active_loop_break_target is `skip = le + 1`.
      if (sub_loop_depth > 0u && target == active_loop_break_target) {
        if (cf.cond_jmp.IsUnconditional()) {
          out << ind << "break;\n";
          pos = end;
        } else {
          out << ind << "if (" << FormatCfBranchCond(cf.cond_jmp) << ") break;\n";
          ++pos;
        }
        continue;
      }
      if (target <= pos || target > end) {
        return false;
      }
      if (cf.cond_jmp.IsUnconditional()) {
        pos = (target == end) ? end : target;
        continue;
      }

      const std::string cond = FormatCfBranchCond(cf.cond_jmp);
      const bool branch_varying = cur_varying || cf.cond_jmp.IsPredicated();
      bool has_else = false;
      uint32_t merge = 0u;
      if (target > pos + 1u &&
          ctx.cfs[target - 1u].GetOpcode() == ControlFlowOpcode::kCondJmp &&
          ctx.cfs[target - 1u].cond_jmp.IsUnconditional()) {
        merge = ctx.cfs[target - 1u].cond_jmp.GetAddress();
        if (merge > target && merge <= end) {
          has_else = true;
        }
      }

      // Xenos `cjmp cond -> target` jumps when `cond` is true, so fallthrough executes on `!(cond)`.
      const RawVfetchState saved_prev = prev_full;
      RawVfetchState then_prev = saved_prev;
      bool then_any_exit = false;
      bool then_pred_exit = false;
      out << ind << "[branch] if (!(" << cond << ")) {\n";
      const uint32_t then_end = has_else ? (target - 1u) : target;
      if (!TryEmitStructuredCfRange(ctx, pos + 1u, then_end, ind + "  ", total_loop_depth,
                                    sub_loop_depth, branch_varying, active_loop_break_target,
                                    in_subroutine, call_depth, branch_depth + 1u, then_prev,
                                    then_any_exit, then_pred_exit, out)) {
        return false;
      }
      if (has_else) {
        RawVfetchState else_prev = saved_prev;
        bool else_any_exit = false;
        bool else_pred_exit = false;
        out << ind << "} else {\n";
        if (!TryEmitStructuredCfRange(ctx, target, merge, ind + "  ", total_loop_depth,
                                      sub_loop_depth, branch_varying, active_loop_break_target,
                                      in_subroutine, call_depth, branch_depth + 1u, else_prev,
                                      else_any_exit, else_pred_exit, out)) {
          return false;
        }
        out << ind << "}\n";
        if (!SameRawVfetchState(then_prev, saved_prev) ||
            !SameRawVfetchState(else_prev, saved_prev)) {
          prev_full = RawVfetchState{};
        }
        out_any_exit = out_any_exit || then_any_exit || else_any_exit;
        out_pred_exit = out_pred_exit || then_pred_exit || else_pred_exit ||
                        (branch_varying && (then_any_exit || else_any_exit));
        pos = merge;
      } else {
        out << ind << "}\n";
        if (!SameRawVfetchState(then_prev, saved_prev)) {
          prev_full = RawVfetchState{};
        }
        out_any_exit = out_any_exit || then_any_exit;
        out_pred_exit = out_pred_exit || then_pred_exit || (branch_varying && then_any_exit);
        pos = target;
      }
      continue;
    }

    if (op == ControlFlowOpcode::kCondCall) {
      const uint32_t callee = cf.cond_call.GetAddress();
      if (callee >= cf_count || call_depth >= 4u) {
        return false;
      }
      if (std::find(ctx.call_stack_targets.begin(), ctx.call_stack_targets.end(), callee) !=
          ctx.call_stack_targets.end()) {
        return false;
      }
      uint32_t sub_end = 0u;
      bool has_early_return = false;
      if (!FindSubroutineEnd(ctx.cfs, callee, sub_end, has_early_return)) {
        return false;
      }

      const bool is_uncond = cf.cond_call.IsUnconditional();
      const bool callee_varying = cur_varying || (total_loop_depth > 0u) ||
                                  (!is_uncond && cf.cond_call.IsPredicated());
      std::string call_ind = ind;
      if (!is_uncond) {
        out << ind << "[branch] if (" << FormatCfBranchCond(cf.cond_call) << ") {\n";
        call_ind += "  ";
      }
      std::string body_ind = call_ind;
      if (has_early_return) {
        out << call_ind << "do {\n";
        body_ind += "  ";
      }
      const RawVfetchState saved_prev = prev_full;
      RawVfetchState call_prev = saved_prev;
      bool sub_any_exit = false;
      bool sub_pred_exit = false;
      ctx.call_stack_targets.push_back(callee);
      const bool sub_ok = TryEmitStructuredCfRange(
          ctx, callee, sub_end, body_ind, total_loop_depth, 0u, callee_varying, 0xFFFFFFFFu, true,
          call_depth + 1u, branch_depth + (is_uncond ? 0u : 1u), call_prev, sub_any_exit,
          sub_pred_exit, out);
      ctx.call_stack_targets.pop_back();
      if (!sub_ok) {
        return false;
      }
      if (has_early_return) {
        out << call_ind << "} while (false);\n";
      }
      if (!is_uncond) {
        out << ind << "}\n";
      }
      if (!SameRawVfetchState(call_prev, saved_prev)) {
        // Early returns can skip post-return vfetch_full updates, so reset prev_full conservatively.
        prev_full = (is_uncond && !has_early_return) ? call_prev : RawVfetchState{};
      }
      ++pos;
      continue;
    }

    if (op == ControlFlowOpcode::kReturn) {
      if (!in_subroutine) {
        // Skipping a return outside a function call is a well-defined no-op on Xenos.
        ++pos;
        continue;
      }
      if (sub_loop_depth == 0u) {
        out << ind << "break;\n";
        out_any_exit = true;
        if (cur_varying) {
          out_pred_exit = true;
        }
        pos = end;
        continue;
      }
      return false;
    }

    return false;
  }
  return true;
}

struct DagNode {
  uint32_t succ[2]{};
  uint32_t succ_count = 0u;
};

struct DagDfsFrame {
  uint32_t node = 0u;
  uint32_t next_succ = 0u;
};

struct AcyclicDagContext {
  const XenosShaderTranslateInput& input;
  const std::unordered_map<uint32_t, const XenosVfetchPatchSlot*>& patch_map;
  const PreScanState& st;
  const std::vector<ControlFlowInstruction>& cfs;
  const std::vector<uint32_t>& ipdom;
  uint32_t exit_pc = 0u;
  uint32_t emitted_nodes = 0u;
  bool uses_early_exit = false;
};

bool EmitDagRegion(AcyclicDagContext& ctx,
                   uint32_t u,
                   uint32_t stop_pc,
                   const std::string& ind,
                   bool in_varying,
                   uint32_t branch_depth,
                   RawVfetchState& prev_full,
                   bool& out_any_exit,
                   bool& out_pred_exit,
                   std::ostringstream& out) {
  if (branch_depth > 32u || ctx.emitted_nodes > 1024u) {
    return false;
  }

  while (u != stop_pc && u != ctx.exit_pc) {
    if (++ctx.emitted_nodes > 1024u) {
      return false;
    }
    const bool cur_varying = in_varying || out_pred_exit;
    const ControlFlowInstruction& cf = ctx.cfs[u];
    const ControlFlowOpcode op = cf.GetOpcode();
    if (IsIgnorableCfOpcode(op)) {
      u = u + 1u;
      continue;
    }

    uint32_t exec_addr = 0u;
    uint32_t exec_count = 0u;
    uint32_t seq = 0u;
    bool is_end = false;
    if (ExtractExecFields(cf, exec_addr, exec_count, seq, is_end)) {
      const bool is_pred = (op == ControlFlowOpcode::kCondExecPred ||
                            op == ControlFlowOpcode::kCondExecPredEnd);
      const bool in_dyn = cur_varying || is_pred;
      bool has_cond = false;
      const std::string cond = FormatExecCond(cf, has_cond);
      if (is_end) {
        if (has_cond) {
          const RawVfetchState saved_prev = prev_full;
          RawVfetchState cond_prev = saved_prev;
          out << ind << "if (" << cond << ") {\n";
          EmitExecBody(out, ind + "  ", ctx.input, ctx.patch_map, ctx.st, exec_addr, exec_count,
                       seq, cond_prev, in_dyn);
          out << ind << "  break;\n";
          out << ind << "}\n";
          prev_full = saved_prev;
          ctx.uses_early_exit = true;
          out_any_exit = true;
          if (is_pred || cur_varying) {
            out_pred_exit = true;
          }
          u = u + 1u;
          continue;
        }
        EmitExecBody(out, ind, ctx.input, ctx.patch_map, ctx.st, exec_addr, exec_count, seq,
                     prev_full, in_dyn);
        if (branch_depth > 0u) {
          out << ind << "break;\n";
          ctx.uses_early_exit = true;
          out_any_exit = true;
          if (cur_varying) {
            out_pred_exit = true;
          }
        }
        return true;
      }

      if (has_cond) {
        const RawVfetchState saved_prev = prev_full;
        RawVfetchState cond_prev = saved_prev;
        out << ind << "if (" << cond << ") {\n";
        EmitExecBody(out, ind + "  ", ctx.input, ctx.patch_map, ctx.st, exec_addr, exec_count, seq,
                     cond_prev, in_dyn);
        out << ind << "}\n";
        if (!SameRawVfetchState(cond_prev, saved_prev)) {
          prev_full = RawVfetchState{};
        }
      } else {
        EmitExecBody(out, ind, ctx.input, ctx.patch_map, ctx.st, exec_addr, exec_count, seq,
                     prev_full, in_dyn);
      }
      u = u + 1u;
      continue;
    }

    if (op == ControlFlowOpcode::kCondJmp) {
      const uint32_t target = cf.cond_jmp.GetAddress();
      if (cf.cond_jmp.IsUnconditional()) {
        u = target;
        continue;
      }
      const uint32_t ft = u + 1u;
      const uint32_t merge = ctx.ipdom[u];
      const bool branch_varying = cur_varying || cf.cond_jmp.IsPredicated();
      const std::string cond = FormatCfBranchCond(cf.cond_jmp);
      const RawVfetchState saved_prev = prev_full;

      if (target == merge && ft == merge) {
        u = merge;
        continue;
      }
      if (target == merge) {
        RawVfetchState then_prev = saved_prev;
        bool then_any_exit = false;
        bool then_pred_exit = false;
        out << ind << "[branch] if (!(" << cond << ")) {\n";
        if (!EmitDagRegion(ctx, ft, merge, ind + "  ", branch_varying, branch_depth + 1u,
                           then_prev, then_any_exit, then_pred_exit, out)) {
          return false;
        }
        out << ind << "}\n";
        if (!SameRawVfetchState(then_prev, saved_prev)) {
          prev_full = RawVfetchState{};
        }
        out_any_exit = out_any_exit || then_any_exit;
        out_pred_exit = out_pred_exit || then_pred_exit || (branch_varying && then_any_exit);
      } else if (ft == merge) {
        RawVfetchState else_prev = saved_prev;
        bool else_any_exit = false;
        bool else_pred_exit = false;
        out << ind << "[branch] if (" << cond << ") {\n";
        if (!EmitDagRegion(ctx, target, merge, ind + "  ", branch_varying, branch_depth + 1u,
                           else_prev, else_any_exit, else_pred_exit, out)) {
          return false;
        }
        out << ind << "}\n";
        if (!SameRawVfetchState(else_prev, saved_prev)) {
          prev_full = RawVfetchState{};
        }
        out_any_exit = out_any_exit || else_any_exit;
        out_pred_exit = out_pred_exit || else_pred_exit || (branch_varying && else_any_exit);
      } else {
        RawVfetchState then_prev = saved_prev;
        bool then_any_exit = false;
        bool then_pred_exit = false;
        out << ind << "[branch] if (!(" << cond << ")) {\n";
        if (!EmitDagRegion(ctx, ft, merge, ind + "  ", branch_varying, branch_depth + 1u,
                           then_prev, then_any_exit, then_pred_exit, out)) {
          return false;
        }
        RawVfetchState else_prev = saved_prev;
        bool else_any_exit = false;
        bool else_pred_exit = false;
        out << ind << "} else {\n";
        if (!EmitDagRegion(ctx, target, merge, ind + "  ", branch_varying, branch_depth + 1u,
                           else_prev, else_any_exit, else_pred_exit, out)) {
          return false;
        }
        out << ind << "}\n";
        if (!SameRawVfetchState(then_prev, saved_prev) ||
            !SameRawVfetchState(else_prev, saved_prev)) {
          prev_full = SameRawVfetchState(then_prev, else_prev) ? then_prev : RawVfetchState{};
        }
        out_any_exit = out_any_exit || then_any_exit || else_any_exit;
        out_pred_exit = out_pred_exit || then_pred_exit || else_pred_exit ||
                        (branch_varying && (then_any_exit || else_any_exit));
      }
      u = merge;
      continue;
    }

    return false;
  }

  if (u == ctx.exit_pc && stop_pc != ctx.exit_pc) {
    const bool cur_varying = in_varying || out_pred_exit;
    out << ind << "break;\n";
    ctx.uses_early_exit = true;
    out_any_exit = true;
    if (cur_varying) {
      out_pred_exit = true;
    }
  }
  return true;
}

bool TryEmitAcyclicDagCf(
    const XenosShaderTranslateInput& input,
    const std::unordered_map<uint32_t, const XenosVfetchPatchSlot*>& patch_map,
    const PreScanState& st,
    const std::vector<ControlFlowInstruction>& cfs,
    std::ostringstream& dag_out,
    bool& out_uses_early_exit) {
  out_uses_early_exit = false;
  const uint32_t n = static_cast<uint32_t>(cfs.size());
  if (n == 0u) {
    return false;
  }
  const uint32_t kExit = n;

  // Step A: Build CFG for all nodes reachable from 0u via iterative 3-color DFS.
  std::vector<DagNode> nodes(n + 1u);
  std::vector<uint8_t> state(n + 1u, 0u);  // 0=unvisited, 1=visiting(gray), 2=visited(black)
  std::vector<uint32_t> postorder;
  postorder.reserve(n + 1u);

  auto build_node_succs = [&](uint32_t u) -> bool {
    if (u == kExit) {
      nodes[u].succ_count = 0u;
      return true;
    }
    const ControlFlowInstruction& cf = cfs[u];
    const ControlFlowOpcode op = cf.GetOpcode();
    if (IsIgnorableCfOpcode(op)) {
      nodes[u].succ[0] = u + 1u;
      nodes[u].succ_count = 1u;
      return true;
    }
    uint32_t exec_addr = 0u;
    uint32_t exec_count = 0u;
    uint32_t seq = 0u;
    bool is_end = false;
    if (ExtractExecFields(cf, exec_addr, exec_count, seq, is_end)) {
      bool has_cond = false;
      (void)FormatExecCond(cf, has_cond);
      if (is_end) {
        if (!has_cond) {
          nodes[u].succ[0] = kExit;
          nodes[u].succ_count = 1u;
        } else {
          const uint32_t ft = u + 1u;
          nodes[u].succ[0] = ft;
          nodes[u].succ_count = 1u;
          if (ft != kExit) {
            nodes[u].succ[1] = kExit;
            nodes[u].succ_count = 2u;
          }
        }
      } else {
        nodes[u].succ[0] = u + 1u;
        nodes[u].succ_count = 1u;
      }
      return true;
    }
    if (op == ControlFlowOpcode::kCondJmp) {
      const uint32_t target = cf.cond_jmp.GetAddress();
      if (target > n) {
        return false;
      }
      if (cf.cond_jmp.IsUnconditional()) {
        nodes[u].succ[0] = target;
        nodes[u].succ_count = 1u;
      } else {
        const uint32_t ft = u + 1u;
        nodes[u].succ[0] = ft;
        nodes[u].succ_count = 1u;
        if (target != ft) {
          nodes[u].succ[1] = target;
          nodes[u].succ_count = 2u;
        }
      }
      return true;
    }
    return false;
  };

  if (!build_node_succs(0u)) {
    return false;
  }
  std::vector<DagDfsFrame> dfs_stack;
  dfs_stack.reserve(std::min<uint32_t>(n + 1u, 256u));
  state[0u] = 1u;
  dfs_stack.push_back(DagDfsFrame{0u, 0u});

  while (!dfs_stack.empty()) {
    DagDfsFrame& top = dfs_stack.back();
    const uint32_t u = top.node;
    if (top.next_succ < nodes[u].succ_count) {
      const uint32_t v = nodes[u].succ[top.next_succ++];
      if (state[v] == 1u) {
        return false;  // Cycle detected (back-edge to gray ancestor).
      }
      if (state[v] == 0u) {
        if (!build_node_succs(v)) {
          return false;
        }
        state[v] = 1u;
        dfs_stack.push_back(DagDfsFrame{v, 0u});
      }
    } else {
      state[u] = 2u;
      postorder.push_back(u);
      dfs_stack.pop_back();
    }
  }

  if (state[kExit] != 2u || postorder.empty() || postorder[0] != kExit) {
    return false;
  }

  // Step B: Exact 1-pass Immediate Post-Dominator computation in reverse-topological (postorder) order.
  std::vector<uint32_t> po_idx(n + 1u, 0xFFFFFFFFu);
  for (uint32_t i = 0u; i < static_cast<uint32_t>(postorder.size()); ++i) {
    po_idx[postorder[i]] = i;
  }

  std::vector<uint32_t> ipdom(n + 1u, kExit);
  ipdom[kExit] = kExit;
  for (uint32_t u : postorder) {
    if (u == kExit) {
      continue;
    }
    const DagNode& dn = nodes[u];
    if (dn.succ_count == 0u) {
      return false;
    }
    uint32_t d = dn.succ[0];
    for (uint32_t si = 1u; si < dn.succ_count; ++si) {
      uint32_t a = d;
      uint32_t b = dn.succ[si];
      while (a != b) {
        while (po_idx[a] > po_idx[b]) {
          a = ipdom[a];
        }
        while (po_idx[b] > po_idx[a]) {
          b = ipdom[b];
        }
      }
      d = a;
    }
    ipdom[u] = d;
  }

  // Step C: Recursive structured HLSL emission guided by exact post-dominators.
  AcyclicDagContext ctx{input, patch_map, st, cfs, ipdom, kExit, 0u, false};
  RawVfetchState prev_full;
  bool top_any_exit = false;
  bool top_pred_exit = false;
  std::ostringstream body_ss;
  if (!EmitDagRegion(ctx, 0u, kExit, "  ", false, 0u, prev_full, top_any_exit, top_pred_exit,
                     body_ss)) {
    return false;
  }

  out_uses_early_exit = ctx.uses_early_exit;
  if (ctx.uses_early_exit) {
    const std::string raw = body_ss.str();
    size_t pos = 0u;
    while (pos < raw.size()) {
      const size_t nl = raw.find('\n', pos);
      const size_t end_pos = (nl == std::string::npos) ? raw.size() : (nl + 1u);
      dag_out << "  ";
      dag_out.write(raw.data() + pos, static_cast<std::streamsize>(end_pos - pos));
      pos = end_pos;
    }
  } else {
    dag_out << body_ss.str();
  }
  return true;
}

struct StaticConstUsage {
  bool ok = false;
  bool has_const = false;
  uint32_t max_reg = 0u;
  bool used[256]{};
};

StaticConstUsage ScanStaticConstUsage(const uint32_t* host_ucode_dwords,
                                      uint32_t ucode_dword_count) noexcept {
  StaticConstUsage out;
  if (host_ucode_dwords == nullptr || ucode_dword_count < 3u) {
    return out;
  }
  const uint32_t total_triples = ucode_dword_count / 3u;
  uint32_t cf_pair_bound = total_triples;
  for (uint32_t i = 0u; i < cf_pair_bound; ++i) {
    ControlFlowInstruction ab[2]{};
    UnpackControlFlowInstructions(host_ucode_dwords + static_cast<size_t>(i) * 3u, ab);
    for (uint32_t j = 0u; j < 2u; ++j) {
      uint32_t exec_addr = 0u;
      uint32_t exec_count = 0u;
      uint32_t seq = 0u;
      bool is_end = false;
      if (ExtractExecFields(ab[j], exec_addr, exec_count, seq, is_end) && exec_count > 0u) {
        cf_pair_bound = std::min(cf_pair_bound, exec_addr);
      }
    }
  }
  if (cf_pair_bound == 0u) {
    return out;
  }

  for (uint32_t i = 0u; i < cf_pair_bound; ++i) {
    ControlFlowInstruction ab[2]{};
    UnpackControlFlowInstructions(host_ucode_dwords + static_cast<size_t>(i) * 3u, ab);
    for (uint32_t j = 0u; j < 2u; ++j) {
      uint32_t exec_addr = 0u;
      uint32_t exec_count = 0u;
      uint32_t seq = 0u;
      bool is_end = false;
      if (!ExtractExecFields(ab[j], exec_addr, exec_count, seq, is_end)) {
        continue;
      }
      for (uint32_t k = 0u; k < exec_count; ++k, seq >>= 2u) {
        const uint32_t instr_idx = exec_addr + k;
        if (instr_idx >= total_triples) {
          return out;
        }
        if ((seq & 1u) != 0u) {
          continue;
        }
        const uint32_t* ptr = host_ucode_dwords + static_cast<size_t>(instr_idx) * 3u;
        AluInstruction aop{};
        std::memcpy(&aop, ptr, sizeof(aop));
        if (aop.IsConst0Addressed() || aop.IsConst1Addressed()) {
          return out;
        }
        const AluVectorOpcode vop = aop.GetVectorOpcode();
        const AluScalarOpcode sop = aop.GetScalarOpcode();
        const bool do_vec = (aop.GetVectorWriteMask() != 0u) || VecOpChangesState(vop);
        const bool do_sca = (aop.GetScalarWriteMask() != 0u) || ScaOpUpdatesPs(sop);
        if (do_vec) {
          const uint32_t vcnt = GetVecOpCount(vop);
          for (uint32_t s = 1u; s <= vcnt; ++s) {
            if (!aop.IsSrcTemp(s)) {
              const uint32_t reg = aop.GetSrcReg(s) & 0xFFu;
              out.used[reg] = true;
              out.has_const = true;
              if (reg > out.max_reg) {
                out.max_reg = reg;
              }
            }
          }
        }
        if (do_sca && sop != AluScalarOpcode::kRetainPrev && sop != AluScalarOpcode::kSetpClr) {
          if (ScaOpIsConstReg(sop) || !aop.IsSrcTemp(3u)) {
            const uint32_t reg = aop.GetSrcReg(3u) & 0xFFu;
            out.used[reg] = true;
            out.has_const = true;
            if (reg > out.max_reg) {
              out.max_reg = reg;
            }
          }
        }
      }
    }
  }
  out.ok = true;
  return out;
}

}  // namespace

uint32_t ComputeShaderConstVec4Count(const uint32_t* host_ucode_dwords,
                                     uint32_t ucode_dword_count) noexcept {
  const StaticConstUsage usage = ScanStaticConstUsage(host_ucode_dwords, ucode_dword_count);
  if (!usage.ok) {
    return 256u;
  }
  if (!usage.has_const) {
    return 16u;
  }
  const uint32_t rounded = ((usage.max_reg + 1u) + 15u) & ~15u;
  return std::clamp<uint32_t>(rounded, 16u, 256u);
}

XenosConstSlotMap ComputeShaderConstSlotMap(const uint32_t* host_ucode_dwords,
                                            uint32_t ucode_dword_count) noexcept {
  XenosConstSlotMap map;
  auto init_identity = [&map]() noexcept {
    map.compacted = false;
    map.packed_vec4_count = 256u;
    map.ranges.clear();
    for (uint32_t i = 0u; i < 256u; ++i) {
      map.guest_to_packed[i] = static_cast<uint16_t>(i);
    }
  };
  init_identity();
  try {
    const StaticConstUsage usage = ScanStaticConstUsage(host_ucode_dwords, ucode_dword_count);
    if (!usage.ok) {
      return map;
    }
    map.compacted = true;
    if (!usage.has_const) {
      map.packed_vec4_count = 16u;
      return map;
    }
    uint32_t packed = 0u;
    uint32_t reg = 0u;
    while (reg < 256u) {
      if (!usage.used[reg]) {
        ++reg;
        continue;
      }
      const uint32_t start = reg;
      while (reg < 256u && usage.used[reg]) {
        map.guest_to_packed[reg] = static_cast<uint16_t>(packed++);
        ++reg;
      }
      map.ranges.push_back(
          XenosConstSlotRange{static_cast<uint16_t>(start), static_cast<uint16_t>(reg - start)});
    }
    const uint32_t rounded = (packed + 15u) & ~15u;
    map.packed_vec4_count = std::clamp<uint32_t>(rounded, 16u, 256u);
    return map;
  } catch (...) {
    init_identity();
    return map;
  }
}

void PackUniformConstantsFromRanges(const float* guest_consts,
                                    uint32_t guest_float_count,
                                    std::span<const XenosConstSlotRange> ranges,
                                    float* out_packed,
                                    uint32_t packed_float_count) noexcept {
  if (out_packed == nullptr || packed_float_count == 0u) {
    return;
  }
  uint32_t dst = 0u;
  if (guest_consts != nullptr) {
    for (const XenosConstSlotRange& r : ranges) {
      if (dst >= packed_float_count) {
        break;
      }
      const uint32_t src_start = static_cast<uint32_t>(r.guest_start) * 4u;
      const uint32_t want_floats = static_cast<uint32_t>(r.count) * 4u;
      const uint32_t take = std::min(want_floats, packed_float_count - dst);
      if (src_start < guest_float_count) {
        const uint32_t avail = guest_float_count - src_start;
        const uint32_t copy = std::min(take, avail);
        std::memcpy(out_packed + dst, guest_consts + src_start,
                    static_cast<size_t>(copy) * sizeof(float));
        if (copy < take) {
          std::memset(out_packed + dst + copy, 0,
                      static_cast<size_t>(take - copy) * sizeof(float));
        }
      } else {
        std::memset(out_packed + dst, 0, static_cast<size_t>(take) * sizeof(float));
      }
      dst += take;
    }
  }
  if (dst < packed_float_count) {
    std::memset(out_packed + dst, 0,
                static_cast<size_t>(packed_float_count - dst) * sizeof(float));
  }
}

XenosShaderIoContracts CountXenosShaderIoContracts(const uint32_t* host_ucode_dwords,
                                                   uint32_t ucode_dword_count) noexcept {
  XenosShaderIoContracts out{};
  if (host_ucode_dwords == nullptr || ucode_dword_count < 3u || (ucode_dword_count % 3u) != 0u) {
    return out;
  }
  try {
    const uint32_t total_triples = ucode_dword_count / 3u;
    uint32_t cf_pair_bound = total_triples;
    for (uint32_t i = 0u; i < cf_pair_bound; ++i) {
      ControlFlowInstruction ab[2]{};
      UnpackControlFlowInstructions(host_ucode_dwords + static_cast<size_t>(i) * 3u, ab);
      for (uint32_t j = 0u; j < 2u; ++j) {
        uint32_t exec_addr = 0u;
        uint32_t exec_count = 0u;
        uint32_t seq = 0u;
        bool is_end = false;
        if (ExtractExecFields(ab[j], exec_addr, exec_count, seq, is_end) && exec_count > 0u) {
          cf_pair_bound = std::min(cf_pair_bound, exec_addr);
        }
      }
    }
    if (cf_pair_bound == 0u) {
      return out;
    }

    PreScanState st{};
    st.cf_pair_bound = cf_pair_bound;
    RawVfetchState prev_full{};
    const std::unordered_map<uint32_t, const XenosVfetchPatchSlot*> empty_patches;
    std::set<uint8_t> used_vf_slots;
    std::string reg_error;

    for (uint32_t i = 0u; i < cf_pair_bound; ++i) {
      ControlFlowInstruction ab[2]{};
      UnpackControlFlowInstructions(host_ucode_dwords + static_cast<size_t>(i) * 3u, ab);
      for (uint32_t j = 0u; j < 2u; ++j) {
        uint32_t exec_addr = 0u;
        uint32_t exec_count = 0u;
        uint32_t seq = 0u;
        bool is_end = false;
        if (!ExtractExecFields(ab[j], exec_addr, exec_count, seq, is_end)) {
          continue;
        }
        for (uint32_t k = 0u; k < exec_count; ++k, seq >>= 2u) {
          const uint32_t instr_idx = exec_addr + k;
          if (instr_idx >= total_triples) {
            return XenosShaderIoContracts{};
          }
          if ((seq & 1u) == 0u) {
            continue;
          }
          FetchInstruction fop{};
          std::memcpy(&fop, host_ucode_dwords + static_cast<size_t>(instr_idx) * 3u, sizeof(fop));
          if (fop.GetOpcode() == FetchOpcode::kVertexFetch) {
            const uint32_t body_idx =
                instr_idx >= cf_pair_bound ? (instr_idx - cf_pair_bound) : 0u;
            const ResolvedVfetch vf = ResolveVertexFetch(fop.GetVertexFetch(), instr_idx, body_idx,
                                                         empty_patches, nullptr, 0u, prev_full);
            if (vf.uses_memory) {
              if (vf.is_mini && !vf.recompute_local_addr && prev_full.valid &&
                  !prev_full.has_memory) {
                used_vf_slots.insert(static_cast<uint8_t>(prev_full.vf_slot));
                prev_full.has_memory = true;
              }
              used_vf_slots.insert(static_cast<uint8_t>(vf.vf_slot));
            }
          } else {
            const TextureFetchInstruction& top = fop.GetTextureFetch();
            const FetchOpcode fcode = top.GetOpcode();
            if (fcode == FetchOpcode::kTextureFetch ||
                fcode == FetchOpcode::kGetTextureComputedLOD ||
                fcode == FetchOpcode::kGetTextureWeights) {
              if (RegisterSampler(st, static_cast<uint8_t>(top.GetFetchConstantIndex()),
                                  top.GetDimension(), reg_error) < 0) {
                return XenosShaderIoContracts{};
              }
            }
          }
        }
      }
    }

    if (used_vf_slots.size() > kMaxVfetchBuffers) {
      return XenosShaderIoContracts{};
    }
    out.ok = true;
    out.sampler_count = static_cast<uint32_t>(st.samplers.size());
    out.vfetch_buffer_count = static_cast<uint32_t>(used_vf_slots.size());
    return out;
  } catch (...) {
    return XenosShaderIoContracts{};
  }
}

TranslatedHlslResult TranslateXenosUcodeToHlsl(const XenosShaderTranslateInput& input) {
  TranslatedHlslResult res;
  if (input.host_ucode_dwords == nullptr || input.ucode_dword_count < 3u) {
    res.error = "Empty or null Xenos microcode input";
    return res;
  }

  std::unordered_map<uint32_t, const XenosVfetchPatchSlot*> patch_map;
  for (const XenosVfetchPatchSlot& p : input.vfetch_patches) {
    patch_map[p.instr_index] = &p;
  }

  PreScanState st;
  if (!RunPreScan(input, patch_map, st, res.error)) {
    return res;
  }

  const uint32_t full_vec4_count =
      ComputeShaderConstVec4Count(input.host_ucode_dwords, input.ucode_dword_count);
  XenosConstSlotMap const_map =
      ComputeShaderConstSlotMap(input.host_ucode_dwords, input.ucode_dword_count);
  const bool use_sparse_consts =
      const_map.compacted && (const_map.packed_vec4_count < full_vec4_count);
  const uint32_t const_vec4_count =
      use_sparse_consts ? const_map.packed_vec4_count : full_vec4_count;
  st.remap_consts = use_sparse_consts;
  st.guest_to_packed = const_map.guest_to_packed;
  const bool is_vs = (input.stage == XenosShaderStage::kVertex);
  std::ostringstream ss;

  // Resource declarations matching SDL_GPU_SHADERFORMAT_DXBC exact register spaces.
  if (is_vs) {
    const uint32_t ns = static_cast<uint32_t>(st.samplers.size());
    for (const XenosUsedSamplerBinding& sb : st.samplers) {
      const char* ttype = "Texture2D";
      if (sb.dimension == 2u) ttype = "Texture3D";
      else if (sb.dimension == 3u) ttype = "TextureCube";
      ss << ttype << " tex_" << static_cast<uint32_t>(sb.host_register) << " : register(t"
         << static_cast<uint32_t>(sb.host_register) << ", space0);\n";
      ss << "SamplerState smp_" << static_cast<uint32_t>(sb.host_register) << " : register(s"
         << static_cast<uint32_t>(sb.host_register) << ", space0);\n";
    }
    for (const XenosUsedVfetchBinding& vb : st.vfetch_buffers) {
      ss << "ByteAddressBuffer vb_" << static_cast<uint32_t>(vb.host_register) << " : register(t"
         << (ns + static_cast<uint32_t>(vb.host_register)) << ", space0);\n";
    }
    ss << "cbuffer VsConsts : register(b0, space1) {\n"
       << "  float4 c[" << const_vec4_count << "];\n"
       << "};\n"
       << "cbuffer VsMeta : register(b1, space1) {\n"
       << "  uint4 bools;\n"
       << "  uint4 loops[4];\n"
       << "  uint4 vf_info[8];\n"
       << "  float4 ndc_scale;\n"
       << "  float4 ndc_offset;\n"
       << "  uint4 flags;\n"
       << "};\n";
  } else {
    for (const XenosUsedSamplerBinding& sb : st.samplers) {
      const char* ttype = "Texture2D";
      if (sb.dimension == 2u) ttype = "Texture3D";
      else if (sb.dimension == 3u) ttype = "TextureCube";
      ss << ttype << " tex_" << static_cast<uint32_t>(sb.host_register) << " : register(t"
         << static_cast<uint32_t>(sb.host_register) << ", space2);\n";
      ss << "SamplerState smp_" << static_cast<uint32_t>(sb.host_register) << " : register(s"
         << static_cast<uint32_t>(sb.host_register) << ", space2);\n";
    }
    ss << "cbuffer PsConsts : register(b0, space3) {\n"
       << "  float4 c[" << const_vec4_count << "];\n"
       << "};\n"
       << "cbuffer PsMeta : register(b1, space3) {\n"
       << "  uint4 bools;\n"
       << "  uint4 loops[4];\n"
       << "  float4 alpha_test;\n"
       << "  uint4 tex_swiz[16];\n"
       << "  float4 tex_dims[16];\n"
       << "};\n";
  }
  ss << "\n";
  EmitHelpers(ss, st);
  ss << "\n";

  // Stage I/O structs and entry signature.
  // Keep SV_Position first and sort TEXCOORD fields by semantic_id in both VSOut and PSIn so
  // D3D12 signature register order matches across linked stages.
  if (is_vs) {
    struct VsOutField {
      uint8_t semantic_id = 0u;
      bool is_extra = false;
      uint8_t reg_index = 0u;
    };
    std::vector<VsOutField> fields;
    fields.reserve(st.vs_outputs.size() + st.vs_extra_zeros.size());
    for (const InterpInfo& out : st.vs_outputs) {
      fields.push_back(VsOutField{out.semantic_id, false, out.reg_index});
    }
    for (uint8_t extra : st.vs_extra_zeros) {
      fields.push_back(VsOutField{extra, true, 0u});
    }
    std::sort(fields.begin(), fields.end(), [](const VsOutField& a, const VsOutField& b) {
      return a.semantic_id < b.semantic_id;
    });

    ss << "struct VSOut {\n"
       << "  float4 pos : SV_Position;\n";
    for (const VsOutField& f : fields) {
      if (f.is_extra) {
        ss << "  float4 oz_" << static_cast<uint32_t>(f.semantic_id) << " : TEXCOORD"
           << static_cast<uint32_t>(f.semantic_id) << ";\n";
      } else {
        ss << "  float4 o_" << static_cast<uint32_t>(f.reg_index) << " : TEXCOORD"
           << static_cast<uint32_t>(f.semantic_id) << ";\n";
      }
    }
    ss << "};\n\n"
       << "VSOut main(uint vid : SV_VertexID) {\n"
       << "  VSOut out_v = (VSOut)0;\n"
       << "  float4 oPos = float4(0.0, 0.0, 0.0, 1.0);\n";
  } else {
    std::vector<InterpInfo> sorted_inputs = st.ps_inputs;
    std::sort(sorted_inputs.begin(), sorted_inputs.end(),
              [](const InterpInfo& a, const InterpInfo& b) {
                return a.semantic_id < b.semantic_id;
              });

    ss << "struct PSIn {\n"
       << "  float4 sv_pos : SV_Position;\n";
    for (const InterpInfo& in : sorted_inputs) {
      ss << "  float4 in_" << static_cast<uint32_t>(in.reg_index) << " : TEXCOORD"
         << static_cast<uint32_t>(in.semantic_id) << ";\n";
    }
    if (st.uses_param_gen) {
      ss << "  bool is_front : SV_IsFrontFace;\n";
    }
    ss << "};\n\n"
       << "struct PSOut {\n"
       << "  float4 color0 : SV_Target0;\n";
    if (st.writes_depth) {
      ss << "  float depth : SV_Depth;\n";
    }
    ss << "};\n\n"
       << "PSOut main(PSIn in_p) {\n"
       << "  PSOut out_p = (PSOut)0;\n"
       << "  float4 oC0 = float4(0.0, 0.0, 0.0, 0.0);\n";
    if (st.writes_depth) {
      ss << "  float oDepth = 0.0;\n";
    }
  }

  // GPRs and implicit Xenos machine registers.
  // Use scalar locals (r_0..r_N) whenever no instruction indexes GPRs dynamically so FXC keeps
  // registers in SSA temporaries instead of spilling to dcl_indexableTemp x0[].
  if (st.uses_rel_temp) {
    ss << "  float4 r[" << st.num_regs << "];\n"
       << "  [unroll] for (uint ri = 0u; ri < " << st.num_regs << "u; ++ri) {\n"
       << "    r[ri] = float4(0.0, 0.0, 0.0, 0.0);\n"
       << "  }\n";
  } else {
    for (uint32_t ri = 0u; ri < st.num_regs; ++ri) {
      ss << "  float4 r_" << ri << " = float4(0.0, 0.0, 0.0, 0.0);\n";
    }
  }
  if (is_vs) {
    ss << "  " << FormatTempReg(0u, false, st)
       << " = float4((float)((int)vid + (int)flags.y), 0.0, 0.0, 0.0);\n";
  } else {
    for (const InterpInfo& in : st.ps_inputs) {
      if (in.reg_index < st.num_regs) {
        ss << "  " << FormatTempReg(in.reg_index, false, st) << " = in_p.in_"
           << static_cast<uint32_t>(in.reg_index) << ";\n";
      }
    }
    if (st.uses_param_gen) {
      ss << "  " << FormatTempReg(st.param_gen_pos, false, st)
         << " = float4(in_p.is_front ? floor(in_p.sv_pos.x) : -floor(in_p.sv_pos.x), "
            "floor(in_p.sv_pos.y), 0.0, 0.0);\n";
    }
  }
  if (st.uses_ps) ss << "  float ps = 0.0;\n";
  if (st.uses_p0) ss << "  bool p0 = false;\n";
  if (st.uses_a0) ss << "  int a0 = 0;\n";
  if (st.uses_aL) ss << "  int aL = 0;\n";
  if (st.uses_vfetch) ss << "  int vf_byte_addr = 0;\n";
  if (st.uses_tex_lod_grad) {
    ss << "  float tex_lod = 0.0;\n"
       << "  float3 tex_grad_h = float3(0.0, 0.0, 0.0);\n"
       << "  float3 tex_grad_v = float3(0.0, 0.0, 0.0);\n";
  }

  // Pass 2: emit CF body (straight-line, structured inline loops, or [branch] switch(pc) fallback).
  RawVfetchState prev_full;
  if (!st.has_flow_control || st.use_structured_loops) {
    const bool wrap_do = st.has_cond_exec_end;
    if (wrap_do) {
      ss << "  do {\n";
    }
    std::string ind = wrap_do ? "    " : "  ";
    std::vector<uint32_t> active_loops;
    bool ended = false;
    bool pred_exit = false;
    for (uint32_t i = 0; i < st.cf_pair_bound && !ended; ++i) {
      ControlFlowInstruction ab[2]{};
      UnpackControlFlowInstructions(input.host_ucode_dwords + static_cast<size_t>(i) * 3u, ab);
      for (uint32_t j = 0; j < 2u && !ended; ++j) {
        const uint32_t cf_idx = i * 2u + j;
        const ControlFlowInstruction& cf = ab[j];
        const ControlFlowOpcode cf_op = cf.GetOpcode();
        if (cf_op == ControlFlowOpcode::kLoopStart) {
          // Xenos loop constants span 0..15 (VS) and 16..31 (PS); each stage holds 16 (4 uint4).
          const uint32_t lid = cf.loop_start.GetLoopID() & 15u;
          const std::string tag = std::to_string(cf_idx);
          ss << ind << "{\n"
             << ind << "  uint lc_" << tag << " = loops[" << (lid >> 2u) << "][" << (lid & 3u)
             << "];\n"
             << ind << "  uint lcnt_" << tag << " = lc_" << tag << " & 0xFFu;\n"
             << ind << "  int lstep_" << tag << " = ((int)(lc_" << tag << " << 8u)) >> 24;\n"
             << ind << "  int saved_aL_" << tag << " = aL;\n"
             << ind << "  if (lcnt_" << tag << " > 0u) {\n";
          if (!cf.loop_start.IsRepeat()) {
            ss << ind << "    aL = (int)((lc_" << tag << " >> 8u) & 0xFFu);\n";
          }
          ss << ind << "    [loop] for (uint li_" << tag << " = 0u; li_" << tag << " < lcnt_"
             << tag << "; ++li_" << tag << ") {\n";
          active_loops.push_back(cf_idx);
          ind += "      ";
          continue;
        }
        if (cf_op == ControlFlowOpcode::kLoopEnd && !active_loops.empty()) {
          const std::string tag = std::to_string(active_loops.back());
          active_loops.pop_back();
          if (cf.loop_end.IsPredicatedBreak()) {
            ss << ind << "if (" << (cf.loop_end.GetCondition() ? "p0" : "!p0") << ") break;\n";
          }
          ss << ind << "aL += lstep_" << tag << ";\n";
          ind.resize(ind.size() - 6u);
          ss << ind << "    }\n"
             << ind << "    aL = saved_aL_" << tag << ";\n"
             << ind << "  }\n"
             << ind << "}\n";
          continue;
        }
        uint32_t exec_addr = 0u;
        uint32_t exec_count = 0u;
        uint32_t seq = 0u;
        bool is_end = false;
        if (!ExtractExecFields(cf, exec_addr, exec_count, seq, is_end)) {
          continue;
        }
        const bool is_pred = (cf_op == ControlFlowOpcode::kCondExecPred ||
                              cf_op == ControlFlowOpcode::kCondExecPredEnd);
        const bool in_dyn_loop = !active_loops.empty() || pred_exit || is_pred;
        bool has_cond = false;
        const std::string cond = FormatExecCond(cf, has_cond);
        if (has_cond) {
          ss << ind << "if (" << cond << ") {\n";
          EmitExecBody(ss, ind + "  ", input, patch_map, st, exec_addr, exec_count, seq, prev_full,
                       in_dyn_loop);
          if (is_end) {
            ss << ind << "  break;\n";
            if (is_pred) {
              pred_exit = true;
            }
          }
          ss << ind << "}\n";
        } else {
          EmitExecBody(ss, ind, input, patch_map, st, exec_addr, exec_count, seq, prev_full,
                       in_dyn_loop);
          if (is_end) {
            ended = true;
          }
        }
      }
    }
    if (wrap_do) {
      ss << "  } while (false);\n";
    }
  } else {
    std::vector<ControlFlowInstruction> cfs;
    cfs.reserve(st.cf_count);
    for (uint32_t i = 0; i < st.cf_pair_bound; ++i) {
      ControlFlowInstruction ab[2]{};
      UnpackControlFlowInstructions(input.host_ucode_dwords + static_cast<size_t>(i) * 3u, ab);
      cfs.push_back(ab[0]);
      cfs.push_back(ab[1]);
    }
    StructuredCfContext sctx{input, patch_map, st, cfs};
    RawVfetchState struct_prev_full;
    bool top_any_exit = false;
    bool top_pred_exit = false;
    std::ostringstream struct_ss;
    std::ostringstream dag_ss;
    bool dag_uses_early_exit = false;
    if (TryEmitStructuredCfRange(sctx, 0u, static_cast<uint32_t>(cfs.size()), "  ", 0u, 0u, false,
                                 0xFFFFFFFFu, false, 0u, 0u, struct_prev_full, top_any_exit,
                                 top_pred_exit, struct_ss)) {
      res.used_cf_state_machine = false;
      if (sctx.uses_early_exit) {
        ss << "  do {\n" << struct_ss.str() << "  } while (false);\n";
      } else {
        ss << struct_ss.str();
      }
    } else if (TryEmitAcyclicDagCf(input, patch_map, st, cfs, dag_ss, dag_uses_early_exit)) {
      res.used_cf_state_machine = false;
      if (dag_uses_early_exit) {
        ss << "  do {\n" << dag_ss.str() << "  } while (false);\n";
      } else {
        ss << dag_ss.str();
      }
    } else {
      res.used_cf_state_machine = true;
      ss << "  uint pc = 0u;\n"
       << "  uint call_stack[4] = {0u, 0u, 0u, 0u};\n"
       << "  uint call_sp = 0u;\n"
       << "  int loop_cnt[4] = {0, 0, 0, 0};\n"
       << "  int loop_al[4] = {0, 0, 0, 0};\n"
       << "  uint loop_sp = 0u;\n"
       << "  uint cf_guard = 0u;\n"
       << "  [loop] while (pc != 0xFFFFFFFFu && cf_guard < " << kCfGuardLimit << "u) {\n"
       << "    cf_guard++;\n";

    // Collect CF case bodies and emit a balanced binary-search branch tree instead of a switch
    // so FXC stays well within SM5.1 nesting limits (avoiding X3528 on >=64-CF shaders and the
    // plain/forcecase switch internal compiler error 'l-value expected').
    std::vector<std::string> cf_bodies;
    cf_bodies.reserve(st.cf_count);
    for (uint32_t i = 0; i < st.cf_pair_bound; ++i) {
      ControlFlowInstruction ab[2]{};
      UnpackControlFlowInstructions(input.host_ucode_dwords + static_cast<size_t>(i) * 3u, ab);
      for (uint32_t j = 0; j < 2u; ++j) {
        const uint32_t cf_idx = i * 2u + j;
        const uint32_t next_pc = (cf_idx + 1u < st.cf_count) ? (cf_idx + 1u) : 0xFFFFFFFFu;
        const ControlFlowInstruction& cf = ab[j];
        const ControlFlowOpcode op = cf.GetOpcode();
        std::ostringstream bs;

        uint32_t exec_addr = 0u;
        uint32_t exec_count = 0u;
        uint32_t seq = 0u;
        bool is_end = false;
        if (ExtractExecFields(cf, exec_addr, exec_count, seq, is_end)) {
          bool has_cond = false;
          const std::string cond = FormatExecCond(cf, has_cond);
          if (has_cond) {
            bs << "        if (" << cond << ") {\n";
            EmitExecBody(bs, "          ", input, patch_map, st, exec_addr, exec_count, seq,
                         prev_full, true);
            bs << "          pc = " << (is_end ? "0xFFFFFFFFu" : (std::to_string(next_pc) + "u"))
               << ";\n"
               << "        } else {\n"
               << "          pc = " << next_pc << "u;\n"
               << "        }\n";
          } else {
            EmitExecBody(bs, "        ", input, patch_map, st, exec_addr, exec_count, seq,
                         prev_full, true);
            bs << "        pc = " << (is_end ? "0xFFFFFFFFu" : (std::to_string(next_pc) + "u"))
               << ";\n";
          }
        } else if (op == ControlFlowOpcode::kLoopStart) {
          const uint32_t lid = cf.loop_start.GetLoopID() & 15u;
          const uint32_t skip = cf.loop_start.GetAddress();
          bs << "        uint lc = loops[" << (lid >> 2u) << "][" << (lid & 3u) << "];\n"
             << "        uint lcnt = lc & 0xFFu;\n"
             << "        if (lcnt == 0u) {\n"
             << "          pc = " << skip << "u;\n"
             << "        } else {\n"
             << "          if (loop_sp < 4u) {\n"
             << "            loop_cnt[loop_sp] = (int)lcnt;\n"
             << "            loop_al[loop_sp] = aL;\n"
             << "            loop_sp++;\n"
             << "          }\n";
          if (!cf.loop_start.IsRepeat()) {
            bs << "          aL = (int)((lc >> 8u) & 0xFFu);\n";
          }
          bs << "          pc = " << next_pc << "u;\n"
             << "        }\n";
        } else if (op == ControlFlowOpcode::kLoopEnd) {
          const uint32_t lid = cf.loop_end.GetLoopID() & 15u;
          const uint32_t body_pc = cf.loop_end.GetAddress();
          bs << "        uint lc = loops[" << (lid >> 2u) << "][" << (lid & 3u) << "];\n"
             << "        uint lidx = (loop_sp > 0u) ? (loop_sp - 1u) : 0u;\n"
             << "        int lrem = loop_cnt[lidx] - 1;\n"
             << "        loop_cnt[lidx] = lrem;\n";
          if (cf.loop_end.IsPredicatedBreak()) {
            bs << "        bool do_brk = (lrem <= 0) || "
               << (cf.loop_end.GetCondition() ? "p0" : "!p0") << ";\n";
          } else {
            bs << "        bool do_brk = (lrem <= 0);\n";
          }
          bs << "        if (do_brk) {\n"
             << "          if (loop_sp > 0u) { loop_sp--; aL = loop_al[loop_sp]; }\n"
             << "          pc = " << next_pc << "u;\n"
             << "        } else {\n"
             << "          int lstep = ((int)(lc << 8u)) >> 24;\n"
             << "          aL += lstep;\n"
             << "          pc = " << body_pc << "u;\n"
             << "        }\n";
        } else if (op == ControlFlowOpcode::kCondCall) {
          const uint32_t target = cf.cond_call.GetAddress();
          std::string cond = "true";
          if (!cf.cond_call.IsUnconditional()) {
            cond = cf.cond_call.IsPredicated()
                       ? (cf.cond_call.GetCondition() ? "p0" : "!p0")
                       : FormatBoolCond(cf.cond_call.GetBoolAddress(), cf.cond_call.GetCondition());
          }
          bs << "        if (" << cond << ") {\n"
             << "          if (call_sp < 4u) { call_stack[call_sp] = " << next_pc
             << "u; call_sp++; }\n"
             << "          pc = " << target << "u;\n"
             << "        } else {\n"
             << "          pc = " << next_pc << "u;\n"
             << "        }\n";
        } else if (op == ControlFlowOpcode::kReturn) {
          bs << "        if (call_sp > 0u) { call_sp--; pc = call_stack[call_sp]; }\n"
             << "        else { pc = 0xFFFFFFFFu; }\n";
        } else if (op == ControlFlowOpcode::kCondJmp) {
          const uint32_t target = cf.cond_jmp.GetAddress();
          std::string cond = "true";
          if (!cf.cond_jmp.IsUnconditional()) {
            cond = cf.cond_jmp.IsPredicated()
                       ? (cf.cond_jmp.GetCondition() ? "p0" : "!p0")
                       : FormatBoolCond(cf.cond_jmp.GetBoolAddress(), cf.cond_jmp.GetCondition());
          }
          bs << "        if (" << cond << ") { pc = " << target << "u; }\n"
             << "        else { pc = " << next_pc << "u; }\n";
        } else {
          bs << "        pc = " << next_pc << "u;\n";
        }
        cf_bodies.push_back(bs.str());
      }
    }

    auto emit_tree = [&](auto&& self, size_t lo, size_t hi, const std::string& ind) -> void {
      if (lo >= hi) {
        ss << ind << "pc = 0xFFFFFFFFu;\n";
        return;
      }
      if (hi - lo == 1u) {
        ss << ind << "[branch] if (pc == " << lo << "u) {\n"
           << cf_bodies[lo]
           << ind << "} else {\n"
           << ind << "  pc = 0xFFFFFFFFu;\n"
           << ind << "}\n";
        return;
      }
      const size_t mid = lo + (hi - lo) / 2u;
      ss << ind << "[branch] if (pc < " << mid << "u) {\n";
      self(self, lo, mid, ind + "  ");
      ss << ind << "} else {\n";
      self(self, mid, hi, ind + "  ");
      ss << ind << "}\n";
    };
    emit_tree(emit_tree, 0u, cf_bodies.size(), "    ");
    ss << "  }\n";
    }
  }

  // Stage epilogue.
  if (is_vs) {
    ss << "  if ((flags.x & 0x400u) == 0u && oPos.w != 0.0) {\n"
       << "    oPos.w = 1.0 / oPos.w;\n"
       << "  }\n"
       << "  if ((flags.x & 0x100u) != 0u) {\n"
       << "    oPos.xy *= oPos.w;\n"
       << "  }\n"
       << "  if ((flags.x & 0x200u) != 0u) {\n"
       << "    oPos.z *= oPos.w;\n"
       << "  }\n"
       << "  oPos.xyz = oPos.xyz * ndc_scale.xyz + ndc_offset.xyz * oPos.w;\n"
       << "  out_v.pos = oPos;\n"
       << "  return out_v;\n"
       << "}\n";
  } else {
    ss << "  if (alpha_test.x > 0.5) {\n"
       << "    uint af = (uint)(alpha_test.y + 0.5);\n"
       << "    float a = oC0.a;\n"
       << "    float rref = alpha_test.z;\n"
       << "    bool alpha_pass = true;\n"
       << "    if (af == 0u) alpha_pass = false;\n"
       << "    else if (af == 1u) alpha_pass = (a < rref);\n"
       << "    else if (af == 2u) alpha_pass = (a == rref);\n"
       << "    else if (af == 3u) alpha_pass = (a <= rref);\n"
       << "    else if (af == 4u) alpha_pass = (a > rref);\n"
       << "    else if (af == 5u) alpha_pass = (a != rref);\n"
       << "    else if (af == 6u) alpha_pass = (a >= rref);\n"
       << "    if (!alpha_pass) discard;\n"
       << "  }\n"
       << "  float exp_scale = (alpha_test.w != 0.0) ? alpha_test.w : 1.0;\n"
       << "  out_p.color0 = oC0 * exp_scale;\n";
    if (st.writes_depth) {
      ss << "  out_p.depth = saturate(oDepth);\n";
    }
    ss << "  return out_p;\n"
       << "}\n";
  }

  res.ok = true;
  res.hlsl = ss.str();
  res.num_samplers = static_cast<uint32_t>(st.samplers.size());
  res.num_storage_buffers = static_cast<uint32_t>(st.vfetch_buffers.size());
  res.num_uniform_buffers = 2u;
  res.const_vec4_count = const_vec4_count;
  if (use_sparse_consts) {
    res.const_ranges = std::move(const_map.ranges);
  } else {
    res.const_ranges.clear();
  }
  res.samplers = std::move(st.samplers);
  res.vfetch_buffers = std::move(st.vfetch_buffers);
  res.semantic_ids = std::move(st.semantic_ids);
  res.writes_depth = st.writes_depth;
  res.uses_discard = st.uses_discard;
  res.uses_param_gen = st.uses_param_gen;
  res.param_gen_pos = st.param_gen_pos;
  return res;
}

}  // namespace doa4::native_render
