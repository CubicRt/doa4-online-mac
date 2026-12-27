// Guest Xenos texture descriptor parser, untiler, endian swapper, and 16-bit unpacker.
#include "render/doa4_native_texture.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

#include <rex/math.h>
#include <rex/memory/endian.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/texture.h>

namespace doa4::native_render {
namespace {

enum class Unpack16Kind : uint8_t {
  kNone = 0,
  k565,
  k1555,
  k4444,
};

struct FormatMapping {
  NativeTextureFormat native = NativeTextureFormat::kUnknown;
  uint32_t output_bytes_per_block = 0;
  Unpack16Kind unpack16 = Unpack16Kind::kNone;
};

constexpr FormatMapping MapTextureFormat(rex::xenos::TextureFormat fmt) noexcept {
  switch (fmt) {
    case rex::xenos::TextureFormat::k_8:
      return {NativeTextureFormat::kR8Unorm, 1u, Unpack16Kind::kNone};
    case rex::xenos::TextureFormat::k_8_8:
      return {NativeTextureFormat::kR8G8Unorm, 2u, Unpack16Kind::kNone};
    case rex::xenos::TextureFormat::k_8_8_8_8:
    case rex::xenos::TextureFormat::k_8_8_8_8_AS_16_16_16_16:
    case rex::xenos::TextureFormat::k_8_8_8_8_A:
      return {NativeTextureFormat::kR8G8B8A8Unorm, 4u, Unpack16Kind::kNone};
    case rex::xenos::TextureFormat::k_5_6_5:
      return {NativeTextureFormat::kR8G8B8A8Unorm, 4u, Unpack16Kind::k565};
    case rex::xenos::TextureFormat::k_1_5_5_5:
      return {NativeTextureFormat::kR8G8B8A8Unorm, 4u, Unpack16Kind::k1555};
    case rex::xenos::TextureFormat::k_4_4_4_4:
      return {NativeTextureFormat::kR8G8B8A8Unorm, 4u, Unpack16Kind::k4444};
    case rex::xenos::TextureFormat::k_DXT1:
    case rex::xenos::TextureFormat::k_DXT1_AS_16_16_16_16:
      return {NativeTextureFormat::kBc1RgbaUnorm, 8u, Unpack16Kind::kNone};
    case rex::xenos::TextureFormat::k_DXT2_3:
    case rex::xenos::TextureFormat::k_DXT2_3_AS_16_16_16_16:
      return {NativeTextureFormat::kBc2RgbaUnorm, 16u, Unpack16Kind::kNone};
    case rex::xenos::TextureFormat::k_DXT4_5:
    case rex::xenos::TextureFormat::k_DXT4_5_AS_16_16_16_16:
      return {NativeTextureFormat::kBc3RgbaUnorm, 16u, Unpack16Kind::kNone};
    case rex::xenos::TextureFormat::k_DXT5A:
      return {NativeTextureFormat::kBc4RUnorm, 8u, Unpack16Kind::kNone};
    case rex::xenos::TextureFormat::k_DXN:
      return {NativeTextureFormat::kBc5RgUnorm, 16u, Unpack16Kind::kNone};
    default:
      return {};
  }
}

constexpr uint64_t Fnv1aMixU32(uint64_t hash, uint32_t value) noexcept {
  constexpr uint64_t kFnvPrime = 0x100000001B3ULL;
  for (uint32_t i = 0u; i < 4u; ++i) {
    hash ^= static_cast<uint64_t>((value >> (i * 8u)) & 0xFFu);
    hash *= kFnvPrime;
  }
  return hash;
}

constexpr uint64_t ComputeTextureKey(uint32_t phys_base,
                                     uint32_t guest_format,
                                     uint32_t width,
                                     uint32_t height,
                                     uint32_t tiled,
                                     uint32_t pitch,
                                     uint32_t endianness,
                                     uint32_t swizzle_raw) noexcept {
  uint64_t hash = 0xCBF29CE484222325ULL;
  hash = Fnv1aMixU32(hash, phys_base);
  hash = Fnv1aMixU32(hash, guest_format);
  hash = Fnv1aMixU32(hash, width);
  hash = Fnv1aMixU32(hash, height);
  hash = Fnv1aMixU32(hash, tiled);
  hash = Fnv1aMixU32(hash, pitch);
  hash = Fnv1aMixU32(hash, endianness);
  hash = Fnv1aMixU32(hash, swizzle_raw);
  return hash;
}

constexpr uint8_t Expand5To8(uint32_t v) noexcept {
  return static_cast<uint8_t>((v * 255u + 15u) / 31u);
}

constexpr uint8_t Expand6To8(uint32_t v) noexcept {
  return static_cast<uint8_t>((v * 255u + 31u) / 63u);
}

void SwapBytes(rex::xenos::Endian endian, void* dst, const void* src, size_t len) noexcept {
  if (len == 0u) {
    return;
  }
  switch (endian) {
    case rex::xenos::Endian::kNone:
      std::memcpy(dst, src, len);
      return;
    case rex::xenos::Endian::k8in16: {
      const size_t aligned = len & ~size_t(1u);
      if (aligned != 0u) {
        rex::xenos::CopySwapBlock(endian, dst, src, aligned);
      }
      if (aligned < len) {
        static_cast<uint8_t*>(dst)[aligned] = static_cast<const uint8_t*>(src)[aligned];
      }
      return;
    }
    case rex::xenos::Endian::k8in32: {
      const size_t aligned = len & ~size_t(3u);
      if (aligned != 0u) {
        rex::xenos::CopySwapBlock(endian, dst, src, aligned);
      }
      if (aligned < len) {
        std::memcpy(static_cast<uint8_t*>(dst) + aligned,
                    static_cast<const uint8_t*>(src) + aligned, len - aligned);
      }
      return;
    }
    case rex::xenos::Endian::k16in32: {
      // Call copy_and_swap_16_in_32_unaligned directly with element count (len / 4);
      // rex::xenos::CopySwapBlock passes byte length instead of u32 count for k16in32.
      const size_t words = len / 4u;
      const size_t aligned = words * 4u;
      if (words != 0u) {
        rex::memory::copy_and_swap_16_in_32_unaligned(dst, src, words);
      }
      if (aligned < len) {
        std::memcpy(static_cast<uint8_t*>(dst) + aligned,
                    static_cast<const uint8_t*>(src) + aligned, len - aligned);
      }
      return;
    }
    default:
      std::memcpy(dst, src, len);
      return;
  }
}

void Unpack16ToRgba8(Unpack16Kind kind,
                     const uint8_t* src,
                     uint8_t* dst,
                     size_t texel_count) noexcept {
  for (size_t i = 0u; i < texel_count; ++i) {
    uint16_t v = 0u;
    std::memcpy(&v, src + i * 2u, sizeof(v));
    uint8_t* out = dst + i * 4u;
    // Emit Xenos (X, Y, Z, W) into (R, G, B, A) so TextureFetch::swizzle applies uniformly.
    switch (kind) {
      case Unpack16Kind::k565:
        out[0] = Expand5To8(v & 0x1Fu);
        out[1] = Expand6To8((v >> 5u) & 0x3Fu);
        out[2] = Expand5To8((v >> 11u) & 0x1Fu);
        out[3] = 255u;
        break;
      case Unpack16Kind::k1555:
        out[0] = Expand5To8(v & 0x1Fu);
        out[1] = Expand5To8((v >> 5u) & 0x1Fu);
        out[2] = Expand5To8((v >> 10u) & 0x1Fu);
        out[3] = ((v >> 15u) & 1u) != 0u ? 255u : 0u;
        break;
      case Unpack16Kind::k4444:
        out[0] = static_cast<uint8_t>((v & 0x0Fu) * 17u);
        out[1] = static_cast<uint8_t>(((v >> 4u) & 0x0Fu) * 17u);
        out[2] = static_cast<uint8_t>(((v >> 8u) & 0x0Fu) * 17u);
        out[3] = static_cast<uint8_t>(((v >> 12u) & 0x0Fu) * 17u);
        break;
      default:
        out[0] = 0u;
        out[1] = 0u;
        out[2] = 0u;
        out[3] = 0u;
        break;
    }
  }
}

struct ParsedGuestTexture {
  DecodedTextureInfo info;
  rex::xenos::TextureFetch fetch{};
  rex::xenos::TextureInfo tex_info{};
  const rex::xenos::FormatInfo* fmt_info = nullptr;
  FormatMapping mapping{};
  uint32_t bytes_per_block = 0;
  uint64_t visible_width_blocks = 0;
  uint64_t visible_height_blocks = 0;
  uint64_t output_total_bytes = 0;
};

bool ParseGuestTexture(const uint32_t fetch_dwords[6], ParsedGuestTexture* out) noexcept {
  if (fetch_dwords == nullptr || out == nullptr) {
    return false;
  }

  rex::xenos::TextureFetch fetch{};
  std::memcpy(&fetch, fetch_dwords, sizeof(fetch));
  if (fetch.type != rex::xenos::FetchConstantType::kTexture) {
    return false;
  }

  const FormatMapping mapping = MapTextureFormat(fetch.format);
  if (mapping.native == NativeTextureFormat::kUnknown) {
    return false;
  }

  // Guard against SDK REX_ASSERT traps on malformed descriptors before FromFetchConstant.
  switch (fetch.dimension) {
    case rex::xenos::DataDimension::k1D:
      if (fetch.stacked || fetch.tiled || fetch.packed_mips) {
        return false;
      }
      break;
    case rex::xenos::DataDimension::k2DOrStacked:
      break;
    case rex::xenos::DataDimension::kCube:
      if (fetch.stacked || fetch.size_2d.stack_depth != 5u) {
        return false;
      }
      break;
    case rex::xenos::DataDimension::k3D:
      return false;
    default:
      return false;
  }
  if (fetch.mip_min_level > 0u && (fetch.base_address != 0u || fetch.mip_address == 0u)) {
    return false;
  }

  const rex::xenos::FormatInfo* fmt_info = rex::xenos::FormatInfo::Get(fetch.format);
  if (fmt_info == nullptr || fmt_info->block_width == 0u || fmt_info->block_height == 0u) {
    return false;
  }
  const uint32_t bytes_per_block = fmt_info->GetBytesPerBlock();
  if (bytes_per_block == 0u || !std::has_single_bit(bytes_per_block)) {
    return false;
  }

  rex::xenos::TextureInfo tex_info{};
  if (!rex::xenos::TextureInfo::FromFetchConstant(fetch, &tex_info)) {
    return false;
  }

  const uint32_t width = tex_info.width_minus_1 + 1u;
  const uint32_t height = tex_info.height_minus_1 + 1u;
  if (width == 0u || height == 0u) {
    return false;
  }

  const uint64_t visible_width_blocks =
      (static_cast<uint64_t>(width) + fmt_info->block_width - 1u) / fmt_info->block_width;
  const uint64_t visible_height_blocks =
      (static_cast<uint64_t>(height) + fmt_info->block_height - 1u) / fmt_info->block_height;
  if (visible_width_blocks == 0u || visible_height_blocks == 0u) {
    return false;
  }
  if (tex_info.extent.block_pitch_h == 0u) {
    return false;
  }
  if (fetch.dimension != rex::xenos::DataDimension::k1D &&
      visible_width_blocks > tex_info.extent.block_pitch_h) {
    return false;
  }

  const uint64_t output_row_pitch = visible_width_blocks * mapping.output_bytes_per_block;
  if (output_row_pitch == 0u || output_row_pitch > std::numeric_limits<uint32_t>::max()) {
    return false;
  }
  if (output_row_pitch > std::numeric_limits<uint32_t>::max() / visible_height_blocks) {
    return false;
  }
  const uint64_t output_total_bytes = output_row_pitch * visible_height_blocks;
  if (output_total_bytes > std::numeric_limits<size_t>::max()) {
    return false;
  }

  // Mask physical base address to the 512 MB Xbox 360 RAM range (matches SDK).
  const uint32_t phys_base = (static_cast<uint32_t>(fetch.base_address) & 0x1FFFFu) << 12u;

  DecodedTextureInfo info;
  info.phys_base = phys_base;
  info.width = width;
  info.height = height;
  info.row_pitch_bytes = static_cast<uint32_t>(output_row_pitch);
  info.format = mapping.native;
  for (uint32_t i = 0u; i < 4u; ++i) {
    info.swizzle[i] = DecodeSwizzleChannel(fetch_dwords[3], i);
  }
  // Hash the guest Xenos format (not NativeTextureFormat) so distinct guest formats that decode
  // to kR8G8B8A8Unorm (k_8_8_8_8, k_5_6_5, k_1_5_5_5, k_4_4_4_4) never collide.
  info.key = ComputeTextureKey(phys_base, static_cast<uint32_t>(fetch.format), width, height,
                               static_cast<uint32_t>(fetch.tiled),
                               static_cast<uint32_t>(fetch.pitch),
                               static_cast<uint32_t>(fetch.endianness),
                               static_cast<uint32_t>(fetch.swizzle));

  out->info = info;
  out->fetch = fetch;
  out->tex_info = tex_info;
  out->fmt_info = fmt_info;
  out->mapping = mapping;
  out->bytes_per_block = bytes_per_block;
  out->visible_width_blocks = visible_width_blocks;
  out->visible_height_blocks = visible_height_blocks;
  out->output_total_bytes = output_total_bytes;
  return true;
}

}  // namespace

bool DescribeGuestTexture(const uint32_t fetch_dwords[6], DecodedTextureInfo* out) noexcept {
  if (out == nullptr) {
    return false;
  }
  ParsedGuestTexture parsed;
  if (!ParseGuestTexture(fetch_dwords, &parsed)) {
    return false;
  }
  *out = parsed.info;
  return true;
}

bool DecodeGuestTextureMip0(const uint32_t fetch_dwords[6],
                            const uint8_t* phys_mem,
                            size_t phys_mem_size,
                            TextureUploadCmd* out_upload,
                            DecodedTextureInfo* out_info) {
  if (phys_mem == nullptr || out_upload == nullptr) {
    return false;
  }

  ParsedGuestTexture parsed;
  if (!ParseGuestTexture(fetch_dwords, &parsed)) {
    return false;
  }

  // Mip 0 is absent when mip_min_level > 0 (e.g., mip-only fetch with base_address == 0).
  if (parsed.fetch.mip_min_level > 0u) {
    return false;
  }

  const uint64_t bpb = parsed.bytes_per_block;
  const uint64_t w_blk = parsed.visible_width_blocks;
  const uint64_t h_blk = parsed.visible_height_blocks;
  const uint64_t guest_pitch_blk = parsed.tex_info.extent.block_pitch_h;
  const rex::xenos::Endian endian = parsed.tex_info.endianness;

  uint64_t needed_bytes = 0u;
  uint64_t guest_row_bytes = 0u;
  uint64_t visible_row_bytes = 0u;
  if (parsed.tex_info.is_tiled) {
    // Untile invokes SwapBytes per block, so reject sub-word endian swaps wider than a block.
    if ((endian == rex::xenos::Endian::k8in16 && bpb < 2u) ||
        ((endian == rex::xenos::Endian::k8in32 || endian == rex::xenos::Endian::k16in32) &&
         bpb < 4u)) {
      return false;
    }
    if (w_blk > std::numeric_limits<uint32_t>::max() ||
        h_blk > std::numeric_limits<uint32_t>::max()) {
      return false;
    }
    const uint32_t padded_h = rex::RoundUpPow2(static_cast<uint32_t>(h_blk), 32u);
    if (guest_pitch_blk > (0x7FFFFFFFULL / bpb) / std::max<uint32_t>(padded_h, 1u)) {
      return false;
    }
    const uint32_t bpb_log2 = static_cast<uint32_t>(std::countr_zero(parsed.bytes_per_block));
    needed_bytes = rex::xenos::GetTiledAddressUpperBound2D(
        static_cast<uint32_t>(w_blk), static_cast<uint32_t>(h_blk),
        static_cast<uint32_t>(guest_pitch_blk), bpb_log2);
    if (needed_bytes == 0u) {
      return false;
    }
  } else {
    if (guest_pitch_blk > std::numeric_limits<uint64_t>::max() / bpb ||
        w_blk > std::numeric_limits<uint64_t>::max() / bpb) {
      return false;
    }
    guest_row_bytes = guest_pitch_blk * bpb;
    visible_row_bytes = w_blk * bpb;
    if (h_blk - 1u > (std::numeric_limits<uint64_t>::max() - visible_row_bytes) /
                         std::max<uint64_t>(guest_row_bytes, 1u)) {
      return false;
    }
    needed_bytes = (h_blk - 1u) * guest_row_bytes + visible_row_bytes;
  }

  if (needed_bytes > phys_mem_size ||
      static_cast<uint64_t>(parsed.info.phys_base) > phys_mem_size - needed_bytes) {
    return false;
  }

  const uint8_t* src_base = phys_mem + parsed.info.phys_base;

  TextureUploadCmd result;
  result.key = parsed.info.key;
  result.width = parsed.info.width;
  result.height = parsed.info.height;
  result.row_pitch_bytes = parsed.info.row_pitch_bytes;
  result.format = parsed.info.format;
  result.pixels.resize(static_cast<size_t>(parsed.output_total_bytes));

  const bool needs_unpack16 = (parsed.mapping.unpack16 != Unpack16Kind::kNone);
  std::vector<uint8_t> raw16;
  uint8_t* decode_dst = result.pixels.data();
  uint64_t decode_row_bytes = result.row_pitch_bytes;
  if (needs_unpack16) {
    const uint64_t raw16_bytes = w_blk * h_blk * bpb;
    raw16.resize(static_cast<size_t>(raw16_bytes));
    decode_dst = raw16.data();
    decode_row_bytes = w_blk * bpb;
  }

  if (parsed.tex_info.is_tiled) {
    rex::xenos::UntileRegion region{};
    region.offset_x = 0u;
    region.offset_y = 0u;
    region.width = static_cast<uint32_t>(w_blk);
    region.height = static_cast<uint32_t>(h_blk);
    region.input_pitch = static_cast<uint32_t>(guest_pitch_blk);
    region.output_pitch = static_cast<uint32_t>(w_blk);
    region.input_format_info = parsed.fmt_info;
    region.output_format_info = parsed.fmt_info;
    region.copy_callback = [endian](void* dst, const void* src, size_t len) {
      SwapBytes(endian, dst, src, len);
    };
    rex::xenos::Untile(decode_dst, src_base, &region);
  } else {
    for (uint64_t y = 0u; y < h_blk; ++y) {
      SwapBytes(endian, decode_dst + static_cast<size_t>(y * decode_row_bytes),
                src_base + static_cast<size_t>(y * guest_row_bytes),
                static_cast<size_t>(visible_row_bytes));
    }
  }

  if (needs_unpack16) {
    Unpack16ToRgba8(parsed.mapping.unpack16, raw16.data(), result.pixels.data(),
                    static_cast<size_t>(w_blk * h_blk));
  }

  *out_upload = std::move(result);
  if (out_info != nullptr) {
    *out_info = parsed.info;
  }
  return true;
}

}  // namespace doa4::native_render
