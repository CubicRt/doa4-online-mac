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

constexpr uint32_t kMax3DTexDim = 256u;
constexpr uint64_t kMaxDecodedTextureBytes = 64ULL * 1024ULL * 1024ULL;

enum class UnpackKind : uint8_t {
  kNone = 0,
  k565,
  k1555,
  k4444,
  kCtx1,
  kDxt3a,
};

struct FormatMapping {
  NativeTextureFormat native = NativeTextureFormat::kUnknown;
  uint32_t output_bytes_per_block = 0;
  UnpackKind unpack = UnpackKind::kNone;
  bool unpack_to_texels = false;
};

constexpr FormatMapping MapTextureFormat(rex::xenos::TextureFormat fmt) noexcept {
  switch (fmt) {
    case rex::xenos::TextureFormat::k_8:
      return {NativeTextureFormat::kR8Unorm, 1u, UnpackKind::kNone, false};
    case rex::xenos::TextureFormat::k_8_8:
      return {NativeTextureFormat::kR8G8Unorm, 2u, UnpackKind::kNone, false};
    case rex::xenos::TextureFormat::k_8_8_8_8:
    case rex::xenos::TextureFormat::k_8_8_8_8_AS_16_16_16_16:
    case rex::xenos::TextureFormat::k_8_8_8_8_A:
    case rex::xenos::TextureFormat::k_8_8_8_8_GAMMA_EDRAM:
      return {NativeTextureFormat::kR8G8B8A8Unorm, 4u, UnpackKind::kNone, false};
    case rex::xenos::TextureFormat::k_2_10_10_10:
      return {NativeTextureFormat::kR10G10B10A2Unorm, 4u, UnpackKind::kNone, false};
    case rex::xenos::TextureFormat::k_16_16:
      return {NativeTextureFormat::kR16G16Unorm, 4u, UnpackKind::kNone, false};
    case rex::xenos::TextureFormat::k_16_16_16_16:
      return {NativeTextureFormat::kR16G16B16A16Unorm, 8u, UnpackKind::kNone, false};
    case rex::xenos::TextureFormat::k_16_FLOAT:
      return {NativeTextureFormat::kR16Float, 2u, UnpackKind::kNone, false};
    case rex::xenos::TextureFormat::k_16_16_FLOAT:
      return {NativeTextureFormat::kR16G16Float, 4u, UnpackKind::kNone, false};
    case rex::xenos::TextureFormat::k_16_16_16_16_FLOAT:
      return {NativeTextureFormat::kR16G16B16A16Float, 8u, UnpackKind::kNone, false};
    case rex::xenos::TextureFormat::k_32_FLOAT:
      return {NativeTextureFormat::kR32Float, 4u, UnpackKind::kNone, false};
    case rex::xenos::TextureFormat::k_5_6_5:
      return {NativeTextureFormat::kR8G8B8A8Unorm, 4u, UnpackKind::k565, false};
    case rex::xenos::TextureFormat::k_1_5_5_5:
      return {NativeTextureFormat::kR8G8B8A8Unorm, 4u, UnpackKind::k1555, false};
    case rex::xenos::TextureFormat::k_4_4_4_4:
      return {NativeTextureFormat::kR8G8B8A8Unorm, 4u, UnpackKind::k4444, false};
    case rex::xenos::TextureFormat::k_DXT1:
    case rex::xenos::TextureFormat::k_DXT1_AS_16_16_16_16:
      return {NativeTextureFormat::kBc1RgbaUnorm, 8u, UnpackKind::kNone, false};
    case rex::xenos::TextureFormat::k_DXT2_3:
    case rex::xenos::TextureFormat::k_DXT2_3_AS_16_16_16_16:
      return {NativeTextureFormat::kBc2RgbaUnorm, 16u, UnpackKind::kNone, false};
    case rex::xenos::TextureFormat::k_DXT4_5:
    case rex::xenos::TextureFormat::k_DXT4_5_AS_16_16_16_16:
      return {NativeTextureFormat::kBc3RgbaUnorm, 16u, UnpackKind::kNone, false};
    case rex::xenos::TextureFormat::k_DXT3A:
      return {NativeTextureFormat::kR8Unorm, 1u, UnpackKind::kDxt3a, true};
    case rex::xenos::TextureFormat::k_DXT5A:
      return {NativeTextureFormat::kBc4RUnorm, 8u, UnpackKind::kNone, false};
    case rex::xenos::TextureFormat::k_DXN:
      return {NativeTextureFormat::kBc5RgUnorm, 16u, UnpackKind::kNone, false};
    case rex::xenos::TextureFormat::k_CTX1:
      return {NativeTextureFormat::kR8G8Unorm, 2u, UnpackKind::kCtx1, true};
    default:
      return {};
  }
}

constexpr NativeTextureFormat ApplySignedFormat(
    rex::xenos::TextureFormat guest_fmt,
    NativeTextureFormat base_fmt,
    const rex::xenos::TextureFetch& fetch) noexcept {
  const bool sx = (fetch.sign_x == rex::xenos::TextureSign::kSigned);
  const bool sy = (fetch.sign_y == rex::xenos::TextureSign::kSigned);
  const bool sz = (fetch.sign_z == rex::xenos::TextureSign::kSigned);
  const bool sw = (fetch.sign_w == rex::xenos::TextureSign::kSigned);
  switch (guest_fmt) {
    case rex::xenos::TextureFormat::k_8:
      return sx ? NativeTextureFormat::kR8Snorm : base_fmt;
    case rex::xenos::TextureFormat::k_8_8:
    case rex::xenos::TextureFormat::k_CTX1:
      return (sx && sy) ? NativeTextureFormat::kR8G8Snorm : base_fmt;
    case rex::xenos::TextureFormat::k_8_8_8_8:
      return (sx && sy && sz && sw) ? NativeTextureFormat::kR8G8B8A8Snorm : base_fmt;
    case rex::xenos::TextureFormat::k_16_16:
      return (sx && sy) ? NativeTextureFormat::kR16G16Snorm : base_fmt;
    case rex::xenos::TextureFormat::k_16_16_16_16:
      return (sx && sy && sz && sw) ? NativeTextureFormat::kR16G16B16A16Snorm : base_fmt;
    default:
      return base_fmt;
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
                                     uint32_t dimension,
                                     uint32_t width,
                                     uint32_t height,
                                     uint32_t depth_or_layers,
                                     uint32_t tiled,
                                     uint32_t pitch,
                                     uint32_t endianness,
                                     uint32_t swizzle_raw,
                                     uint32_t sign_bits) noexcept {
  uint64_t hash = 0xCBF29CE484222325ULL;
  hash = Fnv1aMixU32(hash, phys_base);
  hash = Fnv1aMixU32(hash, guest_format);
  hash = Fnv1aMixU32(hash, dimension);
  hash = Fnv1aMixU32(hash, width);
  hash = Fnv1aMixU32(hash, height);
  hash = Fnv1aMixU32(hash, depth_or_layers);
  hash = Fnv1aMixU32(hash, tiled);
  hash = Fnv1aMixU32(hash, pitch);
  hash = Fnv1aMixU32(hash, endianness);
  hash = Fnv1aMixU32(hash, swizzle_raw);
  hash = Fnv1aMixU32(hash, sign_bits);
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

void Unpack16ToRgba8(UnpackKind kind,
                     const uint8_t* src,
                     uint8_t* dst,
                     size_t texel_count) noexcept {
  for (size_t i = 0u; i < texel_count; ++i) {
    uint16_t v = 0u;
    std::memcpy(&v, src + i * 2u, sizeof(v));
    uint8_t* out = dst + i * 4u;
    // Emit Xenos (X, Y, Z, W) into (R, G, B, A) so TextureFetch::swizzle applies uniformly.
    switch (kind) {
      case UnpackKind::k565:
        out[0] = Expand5To8(v & 0x1Fu);
        out[1] = Expand6To8((v >> 5u) & 0x3Fu);
        out[2] = Expand5To8((v >> 11u) & 0x1Fu);
        out[3] = 255u;
        break;
      case UnpackKind::k1555:
        out[0] = Expand5To8(v & 0x1Fu);
        out[1] = Expand5To8((v >> 5u) & 0x1Fu);
        out[2] = Expand5To8((v >> 10u) & 0x1Fu);
        out[3] = ((v >> 15u) & 1u) != 0u ? 255u : 0u;
        break;
      case UnpackKind::k4444:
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

void UnpackCtx1Slice(const uint8_t* swapped_blocks,
                     uint64_t w_blk,
                     uint64_t h_blk,
                     uint32_t width,
                     uint32_t height,
                     uint32_t dst_row_pitch,
                     uint8_t* dst) {
  for (uint64_t by = 0u; by < h_blk; ++by) {
    const uint32_t copy_h =
        std::min<uint32_t>(4u, height - static_cast<uint32_t>(by * 4u));
    for (uint64_t bx = 0u; bx < w_blk; ++bx) {
      const uint32_t copy_w =
          std::min<uint32_t>(4u, width - static_cast<uint32_t>(bx * 4u));
      uint8_t block_out[4u * 4u * 2u]{};
      // Pass kNone because swapped_blocks is already byte-swapped by SwapBytes (avoids SDK
      // CopySwapBlock k16in32 overflow).
      rex::xenos::ConvertTexelCTX1ToR8G8(
          rex::xenos::Endian::kNone, block_out,
          swapped_blocks + static_cast<size_t>((by * w_blk + bx) * 8u), 8u);
      for (uint32_t oy = 0u; oy < copy_h; ++oy) {
        std::memcpy(
            dst + static_cast<size_t>(by * 4u + oy) * dst_row_pitch +
                static_cast<size_t>(bx * 4u) * 2u,
            block_out + static_cast<size_t>(oy) * 8u,
            static_cast<size_t>(copy_w) * 2u);
      }
    }
  }
}

void UnpackDxt3aSlice(const uint8_t* swapped_blocks,
                      uint64_t w_blk,
                      uint64_t h_blk,
                      uint32_t width,
                      uint32_t height,
                      uint32_t dst_row_pitch,
                      uint8_t* dst) noexcept {
  for (uint64_t by = 0u; by < h_blk; ++by) {
    const uint32_t copy_h =
        std::min<uint32_t>(4u, height - static_cast<uint32_t>(by * 4u));
    for (uint64_t bx = 0u; bx < w_blk; ++bx) {
      const uint32_t copy_w =
          std::min<uint32_t>(4u, width - static_cast<uint32_t>(bx * 4u));
      const uint8_t* blk = swapped_blocks + static_cast<size_t>((by * w_blk + bx) * 8u);
      for (uint32_t oy = 0u; oy < copy_h; ++oy) {
        uint16_t row_bits = 0u;
        std::memcpy(&row_bits, blk + oy * 2u, sizeof(row_bits));
        uint8_t* out_row = dst + static_cast<size_t>(by * 4u + oy) * dst_row_pitch +
                           static_cast<size_t>(bx * 4u);
        for (uint32_t ox = 0u; ox < copy_w; ++ox) {
          const uint8_t a4 = static_cast<uint8_t>((row_bits >> (ox * 4u)) & 0x0Fu);
          out_row[ox] = static_cast<uint8_t>((a4 << 4u) | a4);
        }
      }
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
  uint64_t slice_output_bytes = 0;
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
  NativeTextureDimension native_dim = NativeTextureDimension::k2D;
  switch (fetch.dimension) {
    case rex::xenos::DataDimension::k1D:
      if (fetch.stacked || fetch.tiled || fetch.packed_mips) {
        return false;
      }
      native_dim = NativeTextureDimension::k2D;
      break;
    case rex::xenos::DataDimension::k2DOrStacked:
      native_dim = NativeTextureDimension::k2D;
      break;
    case rex::xenos::DataDimension::kCube:
      if (fetch.stacked || fetch.size_2d.stack_depth != 5u) {
        return false;
      }
      native_dim = NativeTextureDimension::kCube;
      break;
    case rex::xenos::DataDimension::k3D:
      if (fetch.stacked) {
        return false;
      }
      native_dim = NativeTextureDimension::k3D;
      break;
    default:
      return false;
  }
  // Accept mip_min_level > 0 only for base-resident descriptors (base_address != 0,
  // mip_address == 0, mip_max_level == 0), as set by DOA4 via D3DSAMP_MAXMIPLEVEL
  // (sub_82758318; e.g. fetch=[0x84000002, 0x14E34052, 0x003FE1FF, 0x00280D10,
  // 0x003D0007, 0x00000200]). Reject aliased/mip-only/chained mip_min_level > 0
  // descriptors so mip 1+ is never mis-decoded at mip-0 dimensions.
  if (fetch.mip_min_level > 0u &&
      (fetch.base_address == 0u || fetch.mip_address != 0u || fetch.mip_max_level != 0u)) {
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
  uint32_t depth_or_layers = 1u;
  if (native_dim == NativeTextureDimension::kCube) {
    depth_or_layers = 6u;
  } else if (native_dim == NativeTextureDimension::k3D) {
    depth_or_layers = tex_info.depth_or_array_size_minus_1 + 1u;
    if (width > kMax3DTexDim || height > kMax3DTexDim || depth_or_layers > kMax3DTexDim) {
      return false;
    }
  }
  if (width == 0u || height == 0u || depth_or_layers == 0u) {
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

  const uint64_t output_row_pitch = mapping.unpack_to_texels
                                        ? static_cast<uint64_t>(width) * mapping.output_bytes_per_block
                                        : visible_width_blocks * mapping.output_bytes_per_block;
  const uint64_t output_rows =
      mapping.unpack_to_texels ? static_cast<uint64_t>(height) : visible_height_blocks;
  if (output_row_pitch == 0u || output_row_pitch > std::numeric_limits<uint32_t>::max()) {
    return false;
  }
  if (output_row_pitch > std::numeric_limits<uint32_t>::max() / output_rows) {
    return false;
  }
  const uint64_t slice_output_bytes = output_row_pitch * output_rows;
  if (slice_output_bytes > kMaxDecodedTextureBytes / depth_or_layers) {
    return false;
  }
  const uint64_t output_total_bytes = slice_output_bytes * depth_or_layers;
  if (output_total_bytes > std::numeric_limits<size_t>::max()) {
    return false;
  }

  // Mask physical base address to the 512 MB Xbox 360 RAM range (matches SDK).
  const uint32_t phys_base = (static_cast<uint32_t>(fetch.base_address) & 0x1FFFFu) << 12u;

  const uint32_t sign_bits =
      static_cast<uint32_t>(fetch.sign_x) | (static_cast<uint32_t>(fetch.sign_y) << 2u) |
      (static_cast<uint32_t>(fetch.sign_z) << 4u) | (static_cast<uint32_t>(fetch.sign_w) << 6u);

  DecodedTextureInfo info;
  info.phys_base = phys_base;
  info.width = width;
  info.height = height;
  info.row_pitch_bytes = static_cast<uint32_t>(output_row_pitch);
  info.format = ApplySignedFormat(fetch.format, mapping.native, fetch);
  info.dimension = native_dim;
  info.depth_or_layers = depth_or_layers;
  for (uint32_t i = 0u; i < 4u; ++i) {
    info.swizzle[i] = DecodeSwizzleChannel(fetch_dwords[3], i);
  }
  // Hash the guest Xenos format and channel signedness so distinct guest formats/SNORM variants
  // that share dimensions never collide.
  info.key = ComputeTextureKey(phys_base, static_cast<uint32_t>(fetch.format),
                               static_cast<uint32_t>(native_dim), width, height, depth_or_layers,
                               static_cast<uint32_t>(fetch.tiled),
                               static_cast<uint32_t>(fetch.pitch),
                               static_cast<uint32_t>(fetch.endianness),
                               static_cast<uint32_t>(fetch.swizzle), sign_bits);

  out->info = info;
  out->fetch = fetch;
  out->tex_info = tex_info;
  out->fmt_info = fmt_info;
  out->mapping = mapping;
  out->bytes_per_block = bytes_per_block;
  out->visible_width_blocks = visible_width_blocks;
  out->visible_height_blocks = visible_height_blocks;
  out->slice_output_bytes = slice_output_bytes;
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

  // Mip 0 is absent when mip_min_level > 0 unless it is a base-resident descriptor
  // (base_address != 0, mip_address == 0, mip_max_level == 0; see ParseGuestTexture),
  // or when mip_max_level > 0 with base_address == 0 and mip_address != 0 (mip-only stream).
  if (parsed.fetch.mip_min_level > 0u &&
      (parsed.fetch.base_address == 0u || parsed.fetch.mip_address != 0u ||
       parsed.fetch.mip_max_level != 0u)) {
    return false;
  }
  if (parsed.tex_info.mip_max_level > 0u && parsed.fetch.base_address == 0u &&
      parsed.fetch.mip_address != 0u) {
    return false;
  }

  const uint64_t bpb = parsed.bytes_per_block;
  const uint64_t w_blk = parsed.visible_width_blocks;
  const uint64_t h_blk = parsed.visible_height_blocks;
  const uint64_t depth_or_layers = parsed.info.depth_or_layers;
  const uint64_t guest_pitch_blk = parsed.tex_info.extent.block_pitch_h;
  const uint64_t guest_height_blk = parsed.tex_info.extent.block_pitch_v;
  const rex::xenos::Endian endian = parsed.tex_info.endianness;
  const bool is_3d = (parsed.info.dimension == NativeTextureDimension::k3D);
  const bool is_cube = (parsed.info.dimension == NativeTextureDimension::kCube);

  uint64_t needed_bytes = 0u;
  uint64_t guest_row_bytes = 0u;
  uint64_t visible_row_bytes = 0u;
  uint64_t guest_slice_stride = 0u;
  uint32_t bpb_log2 = 0u;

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
    bpb_log2 = static_cast<uint32_t>(std::countr_zero(parsed.bytes_per_block));
    if (is_3d) {
      const uint64_t aligned_depth = rex::RoundUpPow2(static_cast<uint32_t>(depth_or_layers), 4u);
      const uint64_t height_depth_factor =
          std::max<uint64_t>(guest_height_blk * std::max<uint64_t>(aligned_depth, 1u), 1u);
      if (guest_pitch_blk > (0x7FFFFFFFULL / bpb) / height_depth_factor) {
        return false;
      }
      needed_bytes = rex::xenos::GetTiledAddressUpperBound3D(
          static_cast<uint32_t>(w_blk), static_cast<uint32_t>(h_blk),
          static_cast<uint32_t>(depth_or_layers), static_cast<uint32_t>(guest_pitch_blk),
          static_cast<uint32_t>(guest_height_blk), bpb_log2);
      if (needed_bytes == 0u) {
        return false;
      }
    } else {
      const uint32_t padded_h = rex::RoundUpPow2(static_cast<uint32_t>(h_blk), 32u);
      if (guest_pitch_blk > (0x7FFFFFFFULL / bpb) / std::max<uint32_t>(padded_h, 1u)) {
        return false;
      }
      const uint64_t single_face_needed = rex::xenos::GetTiledAddressUpperBound2D(
          static_cast<uint32_t>(w_blk), static_cast<uint32_t>(h_blk),
          static_cast<uint32_t>(guest_pitch_blk), bpb_log2);
      if (single_face_needed == 0u) {
        return false;
      }
      if (is_cube) {
        guest_slice_stride = rex::RoundUpPow2(
            guest_pitch_blk * bpb * static_cast<uint64_t>(padded_h),
            static_cast<uint64_t>(rex::xenos::kTextureSubresourceAlignmentBytes));
        if (guest_slice_stride >
            (std::numeric_limits<uint64_t>::max() - single_face_needed) / (depth_or_layers - 1u)) {
          return false;
        }
        needed_bytes = guest_slice_stride * (depth_or_layers - 1u) + single_face_needed;
      } else {
        needed_bytes = single_face_needed;
      }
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
    const uint64_t single_slice_needed = (h_blk - 1u) * guest_row_bytes + visible_row_bytes;
    if (is_3d || is_cube) {
      if (guest_height_blk == 0u ||
          guest_row_bytes > std::numeric_limits<uint64_t>::max() / guest_height_blk) {
        return false;
      }
      guest_slice_stride = guest_row_bytes * guest_height_blk;
      if (is_cube) {
        const uint64_t align_mask =
            static_cast<uint64_t>(rex::xenos::kTextureSubresourceAlignmentBytes) - 1u;
        if (guest_slice_stride > std::numeric_limits<uint64_t>::max() - align_mask) {
          return false;
        }
        guest_slice_stride = (guest_slice_stride + align_mask) & ~align_mask;
      }
      if (depth_or_layers > 1u) {
        if (guest_slice_stride >
            (std::numeric_limits<uint64_t>::max() - single_slice_needed) / (depth_or_layers - 1u)) {
          return false;
        }
        needed_bytes = guest_slice_stride * (depth_or_layers - 1u) + single_slice_needed;
      } else {
        needed_bytes = single_slice_needed;
      }
    } else {
      needed_bytes = single_slice_needed;
    }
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
  result.dimension = parsed.info.dimension;
  result.depth_or_layers = parsed.info.depth_or_layers;
  result.slice_pitch_bytes = static_cast<uint32_t>(parsed.slice_output_bytes);
  result.phys_addr = parsed.info.phys_base;
  result.pixels.resize(static_cast<size_t>(parsed.output_total_bytes));

  const bool needs_unpack = (parsed.mapping.unpack != UnpackKind::kNone);
  std::vector<uint8_t> raw_slice;
  if (needs_unpack) {
    raw_slice.resize(static_cast<size_t>(w_blk * h_blk * bpb));
  }

  for (uint64_t slice = 0u; slice < depth_or_layers; ++slice) {
    uint8_t* slice_out = result.pixels.data() + static_cast<size_t>(slice * parsed.slice_output_bytes);
    uint8_t* decode_dst = needs_unpack ? raw_slice.data() : slice_out;
    const uint64_t decode_row_bytes =
        needs_unpack ? (w_blk * bpb) : static_cast<uint64_t>(result.row_pitch_bytes);

    if (parsed.tex_info.is_tiled && is_3d) {
      for (uint64_t by = 0u; by < h_blk; ++by) {
        uint8_t* dst_row = decode_dst + static_cast<size_t>(by * decode_row_bytes);
        for (uint64_t bx = 0u; bx < w_blk; ++bx) {
          const int32_t off = rex::xenos::GetTiledOffset3D(
              static_cast<int32_t>(bx), static_cast<int32_t>(by), static_cast<int32_t>(slice),
              static_cast<uint32_t>(guest_pitch_blk), static_cast<uint32_t>(guest_height_blk),
              bpb_log2);
          if (off < 0 || static_cast<uint64_t>(off) + bpb > needed_bytes) {
            return false;
          }
          SwapBytes(endian, dst_row + static_cast<size_t>(bx * bpb), src_base + off,
                    static_cast<size_t>(bpb));
        }
      }
    } else if (parsed.tex_info.is_tiled) {
      const uint8_t* src_slice = src_base + static_cast<size_t>(slice * guest_slice_stride);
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
      rex::xenos::Untile(decode_dst, src_slice, &region);
    } else {
      const uint8_t* src_slice = src_base + static_cast<size_t>(slice * guest_slice_stride);
      for (uint64_t y = 0u; y < h_blk; ++y) {
        SwapBytes(endian, decode_dst + static_cast<size_t>(y * decode_row_bytes),
                  src_slice + static_cast<size_t>(y * guest_row_bytes),
                  static_cast<size_t>(visible_row_bytes));
      }
    }

    if (needs_unpack) {
      switch (parsed.mapping.unpack) {
        case UnpackKind::k565:
        case UnpackKind::k1555:
        case UnpackKind::k4444:
          Unpack16ToRgba8(parsed.mapping.unpack, raw_slice.data(), slice_out,
                          static_cast<size_t>(w_blk * h_blk));
          break;
        case UnpackKind::kCtx1:
          UnpackCtx1Slice(raw_slice.data(), w_blk, h_blk, parsed.info.width, parsed.info.height,
                          result.row_pitch_bytes, slice_out);
          break;
        case UnpackKind::kDxt3a:
          UnpackDxt3aSlice(raw_slice.data(), w_blk, h_blk, parsed.info.width, parsed.info.height,
                           result.row_pitch_bytes, slice_out);
          break;
        default:
          return false;
      }
    }
  }

  *out_upload = std::move(result);
  if (out_info != nullptr) {
    *out_info = parsed.info;
  }
  return true;
}

}  // namespace doa4::native_render
