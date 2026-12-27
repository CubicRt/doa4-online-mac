"""Exercise the Metal sign classifier and worker state without a GPU."""
from pathlib import Path
import subprocess
import tempfile

sdk = Path(__file__).resolve().parents[2] / "out/sdk-source/rexglue-sdk"
shader = (sdk / "include/rex/graphics/metal/metal_shader.h").read_text()
dxbc = sdk / "src/gpu/xenos/pipeline/shader"
translator = (dxbc / "dxbc_translator.h").read_text()
fetch = (dxbc / "dxbc_translator_fetch.cpp").read_text()


def section(src, first, last):
    start = src.index(first)
    return src[start:src.index(last, start)]


pipeline = (sdk / "src/gpu/xenos/metal/metal_pipeline_cache.mm").read_text()
code = """
#include <cassert>
#include <cstdint>
#include <vector>
using u32 = uint32_t;
using u16 = uint16_t;
using u8 = uint8_t;
namespace xenos { enum class TextureSign { kUnsigned, kSigned, kUnsignedBiased, kGamma }; }
namespace xenos {
enum class FetchOpDimension { k2D, kCube };
enum class TextureFilter { kBaseMap, kLinear };
}
struct Test {
  struct FetchPattern { u32 fetch_mask; struct { u8 swizzled_signs; } info[32]; };
  std::vector<FetchPattern> fetch_patterns_{1};
  bool IsPixelShader() const { return true; }
  bool StructuredControlFlowUsed() const { return false; }
""" + section(shader, "  uint32_t GetFetchPlainPattern(", "  bool GetFetchStaticInfo(") + """
""" + section(translator, "  void SetMetalPlainFetchSigns(", "#endif") + """
 public:
  void check() {
    auto& p = fetch_patterns_[0];
    for (u32 slot=0; slot<32; ++slot) {
      p.fetch_mask = 1u << slot;
      for (u32 byte=0; byte<256; ++byte) {
        p.info[slot].swizzled_signs = byte;
        assert(!GetFetchPlainPattern(0) && !GetFetchPlainPattern(2));
        u32 mask = GetFetchPlainPattern(1);
        assert(mask == ((byte & 0xaa) ? 0u : p.fetch_mask));
        u8 signs[32] = {};
        signs[slot] = byte;
        SetMetalPlainFetchSigns(mask, signs);
        assert(metal_plain_fetch_mask_ == mask);
        if (mask) {
          u32 tfetch_index = slot;
          u32 packed = """ + section(fetch, "u32(metal_plain_fetch_signs_[tfetch_index])",
                                    ");\n    }") + """;
          for (u32 c=0; c<4; ++c) {
            u32 sign = (packed >> (8*(slot%4)+2*c)) & 3;
            assert(sign <= 1 && sign == ((byte >> (2*c)) & 3));
          }
        }
        for (u32 field=0; field<32; ++field) {
          u32 bit=1u<<slot, unit_scale=0, zero_exp=0;
          struct { u32 integer_scale_bits; int exp_adjust; } info = {
            0x80000000u | (1u<<field), int(byte%64)-32
          };
          """ + section(pipeline, "if (!(info.integer_scale_bits & 0xFFFFFu))", "\n        }") + """
          SetMetalPlainFetchSigns(mask, signs, unit_scale, zero_exp);
          assert(metal_unit_scale_mask_ == (field>=20 ? mask : 0));
          assert(metal_zero_exp_mask_ == (byte%64==32 ? mask : 0));
        }
        for (u32 flags=0; flags<128; ++flags) {
          const u32 slot_bit=1u<<slot;
          SetMetalPlainFetchSigns(mask, signs, 0, 0, flags&1 ? slot_bit : 0);
          struct {
            xenos::FetchOpDimension dimension;
            struct {
              bool use_register_gradients, use_register_lod;
              float lod_bias;
              xenos::TextureFilter mip_filter;
            } attributes;
          } instr = {xenos::FetchOpDimension((flags>>1)&1),
              {bool(flags&4),bool(flags&8),flags&16 ? -0.25f : 0.0f,
               xenos::TextureFilter((flags>>5)&1)}};
          bool use_computed_lod=flags&64;
          """ + section(fetch, "const bool direct_gradients =", "if (direct_gradients)") + """
          assert(direct_gradients == (mask && flags==97));
        }
        SetMetalPlainFetchSigns(0, signs);
        assert(!metal_zero_lod_mask_ && !MetalDirectGradientCount());
        assert(!metal_plain_fetch_mask_ && !metal_unit_scale_mask_ && !metal_zero_exp_mask_);
      }
    }
  }
};
int main() { Test{}.check(); }
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "plain_fetch"
    subprocess.run(["clang++", "-std=c++17", "-x", "c++", "-", "-o", exe],
                   input=code, text=True, check=True)
    subprocess.run([exe], check=True)
print("8192 texture sign/slot and 262144 scale/exponent cases passed")
