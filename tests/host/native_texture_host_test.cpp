// Host test for src/render/doa4_native_texture.h/.cpp (Xenos guest texture decoder & untiler).
// Built and run by run_native_texture_test.bat (uses rex::xenos from %REXSDK_DIR%).

#include "render/doa4_native_texture.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/texture.h>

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

using doa4::native_render::DecodedTextureInfo;
using doa4::native_render::DecodeGuestTextureMip0;
using doa4::native_render::DescribeGuestTexture;
using doa4::native_render::NativeTextureDimension;
using doa4::native_render::NativeTextureFormat;
using doa4::native_render::TextureUploadCmd;

void PackFetch(const rex::xenos::TextureFetch& fetch, uint32_t out[6]) {
  std::memcpy(out, &fetch, sizeof(fetch));
}

rex::xenos::TextureFetch MakeBase2DFetch(rex::xenos::TextureFormat fmt,
                                         uint32_t width,
                                         uint32_t height,
                                         uint32_t pitch_div_32,
                                         bool tiled,
                                         rex::xenos::Endian endian,
                                         uint32_t base_page = 0u) {
  rex::xenos::TextureFetch f{};
  f.type = rex::xenos::FetchConstantType::kTexture;
  f.dimension = rex::xenos::DataDimension::k2DOrStacked;
  f.format = fmt;
  f.tiled = tiled ? 1u : 0u;
  f.endianness = endian;
  f.pitch = pitch_div_32;
  f.base_address = base_page;
  f.size_2d.width = width - 1u;
  f.size_2d.height = height - 1u;
  f.swizzle = REXGPU_SWIZZLE(R, G, B, A);
  return f;
}

uint8_t Expand5To8(uint32_t v) {
  return static_cast<uint8_t>((v * 255u + 15u) / 31u);
}

uint8_t Expand6To8(uint32_t v) {
  return static_cast<uint8_t>((v * 255u + 31u) / 63u);
}

void TestDecodeLinearK8() {
  constexpr uint32_t kWidth = 32u;
  constexpr uint32_t kHeight = 16u;
  constexpr uint32_t kGuestRowPitch = 256u;

  rex::xenos::TextureFetch fetch = MakeBase2DFetch(
      rex::xenos::TextureFormat::k_8, kWidth, kHeight, 1u, false, rex::xenos::Endian::kNone, 0u);
  fetch.swizzle = REXGPU_SWIZZLE(0, 0, 0, R);  // A8-style swizzle: (4, 4, 4, 0)
  uint32_t dwords[6]{};
  PackFetch(fetch, dwords);

  std::vector<uint8_t> phys_mem(static_cast<size_t>(kHeight) * kGuestRowPitch, 0xCCu);
  for (uint32_t y = 0u; y < kHeight; ++y) {
    for (uint32_t x = 0u; x < kWidth; ++x) {
      phys_mem[static_cast<size_t>(y) * kGuestRowPitch + x] =
          static_cast<uint8_t>((y * 17u + x * 5u + 3u) & 0xFFu);
    }
  }

  TextureUploadCmd upload;
  DecodedTextureInfo info;
  CHECK(DecodeGuestTextureMip0(dwords, phys_mem.data(), phys_mem.size(), &upload, &info));
  CHECK(upload.format == NativeTextureFormat::kR8Unorm);
  CHECK(upload.width == kWidth);
  CHECK(upload.height == kHeight);
  CHECK(upload.row_pitch_bytes == kWidth);
  CHECK(upload.pixels.size() == static_cast<size_t>(kWidth) * kHeight);
  CHECK(info.key == upload.key);
  CHECK(info.key != 0u);
  CHECK(info.phys_base == 0u);
  CHECK(info.format == NativeTextureFormat::kR8Unorm);
  CHECK(info.row_pitch_bytes == kWidth);
  CHECK(info.swizzle[0] == 4u);
  CHECK(info.swizzle[1] == 4u);
  CHECK(info.swizzle[2] == 4u);
  CHECK(info.swizzle[3] == 0u);

  for (uint32_t y = 0u; y < kHeight; ++y) {
    for (uint32_t x = 0u; x < kWidth; ++x) {
      const uint8_t expected = static_cast<uint8_t>((y * 17u + x * 5u + 3u) & 0xFFu);
      CHECK(upload.pixels[static_cast<size_t>(y) * kWidth + x] == expected);
    }
  }
}

void TestDecodeTiledK8888() {
  constexpr uint32_t kWidth = 32u;
  constexpr uint32_t kHeight = 32u;
  constexpr uint32_t kBasePage = 1u;
  constexpr uint32_t kPhysBase = kBasePage << 12u;

  rex::xenos::TextureFetch fetch = MakeBase2DFetch(
      rex::xenos::TextureFormat::k_8_8_8_8, kWidth, kHeight, 1u, true,
      rex::xenos::Endian::k8in32, kBasePage);
  fetch.swizzle = REXGPU_SWIZZLE(B, G, R, A);
  uint32_t dwords[6]{};
  PackFetch(fetch, dwords);

  const uint32_t upper_bound = rex::xenos::GetTiledAddressUpperBound2D(kWidth, kHeight, 32u, 2u);
  std::vector<uint8_t> phys_mem(static_cast<size_t>(kPhysBase) + upper_bound, 0u);

  for (uint32_t y = 0u; y < kHeight; ++y) {
    for (uint32_t x = 0u; x < kWidth; ++x) {
      const int32_t off =
          rex::xenos::GetTiledOffset2D(static_cast<int32_t>(x), static_cast<int32_t>(y), 32u, 2u);
      CHECK(off >= 0 && static_cast<uint32_t>(off) + 4u <= upper_bound);
      uint8_t* dst = phys_mem.data() + kPhysBase + off;
      // Guest big-endian 32-bit word: [A, B, C, D] -> after k8in32 swap: [D, C, B, A].
      dst[0] = static_cast<uint8_t>(0x10u + (y & 0x3Fu));
      dst[1] = static_cast<uint8_t>(0x40u + (x & 0x3Fu));
      dst[2] = static_cast<uint8_t>((x * 7u + y * 3u) & 0xFFu);
      dst[3] = static_cast<uint8_t>((x ^ y) | 0x80u);
    }
  }

  TextureUploadCmd upload;
  DecodedTextureInfo info;
  CHECK(DecodeGuestTextureMip0(dwords, phys_mem.data(), phys_mem.size(), &upload, &info));
  CHECK(upload.format == NativeTextureFormat::kR8G8B8A8Unorm);
  CHECK(upload.width == kWidth);
  CHECK(upload.height == kHeight);
  CHECK(upload.row_pitch_bytes == kWidth * 4u);
  CHECK(upload.pixels.size() == static_cast<size_t>(kWidth) * kHeight * 4u);
  CHECK(info.phys_base == kPhysBase);
  CHECK(info.swizzle[0] == 2u && info.swizzle[1] == 1u && info.swizzle[2] == 0u &&
        info.swizzle[3] == 3u);

  for (uint32_t y = 0u; y < kHeight; ++y) {
    for (uint32_t x = 0u; x < kWidth; ++x) {
      const uint8_t* px = upload.pixels.data() + (static_cast<size_t>(y) * kWidth + x) * 4u;
      CHECK(px[0] == static_cast<uint8_t>((x ^ y) | 0x80u));
      CHECK(px[1] == static_cast<uint8_t>((x * 7u + y * 3u) & 0xFFu));
      CHECK(px[2] == static_cast<uint8_t>(0x40u + (x & 0x3Fu)));
      CHECK(px[3] == static_cast<uint8_t>(0x10u + (y & 0x3Fu)));
    }
  }
}

void TestDecodeTiledDxt1() {
  constexpr uint32_t kWidth = 32u;
  constexpr uint32_t kHeight = 32u;
  constexpr uint32_t kBlocksX = kWidth / 4u;
  constexpr uint32_t kBlocksY = kHeight / 4u;
  constexpr uint32_t kBlockBytes = 8u;

  rex::xenos::TextureFetch fetch = MakeBase2DFetch(
      rex::xenos::TextureFormat::k_DXT1, kWidth, kHeight, 1u, true, rex::xenos::Endian::k8in16);
  uint32_t dwords[6]{};
  PackFetch(fetch, dwords);

  const uint32_t upper_bound = rex::xenos::GetTiledAddressUpperBound2D(kBlocksX, kBlocksY, 32u, 3u);
  std::vector<uint8_t> phys_mem(upper_bound, 0u);

  for (uint32_t by = 0u; by < kBlocksY; ++by) {
    for (uint32_t bx = 0u; bx < kBlocksX; ++bx) {
      const int32_t off =
          rex::xenos::GetTiledOffset2D(static_cast<int32_t>(bx), static_cast<int32_t>(by), 32u, 3u);
      CHECK(off >= 0 && static_cast<uint32_t>(off) + kBlockBytes <= upper_bound);
      uint8_t* dst = phys_mem.data() + off;
      for (uint32_t i = 0u; i < kBlockBytes; ++i) {
        dst[i] = static_cast<uint8_t>((by * 31u + bx * 13u + i * 7u + 1u) & 0xFFu);
      }
    }
  }

  TextureUploadCmd upload;
  DecodedTextureInfo info;
  CHECK(DecodeGuestTextureMip0(dwords, phys_mem.data(), phys_mem.size(), &upload, &info));
  CHECK(upload.format == NativeTextureFormat::kBc1RgbaUnorm);
  CHECK(upload.width == kWidth);
  CHECK(upload.height == kHeight);
  CHECK(upload.row_pitch_bytes == 64u);
  CHECK(upload.pixels.size() == static_cast<size_t>(kBlocksY) * 64u);
  CHECK(info.row_pitch_bytes == 64u);

  for (uint32_t by = 0u; by < kBlocksY; ++by) {
    for (uint32_t bx = 0u; bx < kBlocksX; ++bx) {
      const uint8_t* blk = upload.pixels.data() + static_cast<size_t>(by) * 64u + bx * kBlockBytes;
      for (uint32_t i = 0u; i < kBlockBytes; ++i) {
        const uint32_t src_i = i ^ 1u;  // k8in16 byte swap inside each 16-bit halfword
        const uint8_t expected =
            static_cast<uint8_t>((by * 31u + bx * 13u + src_i * 7u + 1u) & 0xFFu);
        CHECK(blk[i] == expected);
      }
    }
  }
}

void TestDecode16BitFormats() {
  constexpr uint32_t kWidth = 8u;
  constexpr uint32_t kHeight = 2u;
  constexpr uint32_t kGuestRowPitch = 256u;

  auto write_be16 = [](std::vector<uint8_t>& mem, uint32_t x, uint32_t y, uint16_t host_val) {
    const size_t off = static_cast<size_t>(y) * kGuestRowPitch + static_cast<size_t>(x) * 2u;
    mem[off + 0u] = static_cast<uint8_t>((host_val >> 8u) & 0xFFu);
    mem[off + 1u] = static_cast<uint8_t>(host_val & 0xFFu);
  };

  // k_5_6_5: bits 0..4 = X, bits 5..10 = Y, bits 11..15 = Z, W = 255
  {
    rex::xenos::TextureFetch fetch = MakeBase2DFetch(
        rex::xenos::TextureFormat::k_5_6_5, kWidth, kHeight, 1u, false, rex::xenos::Endian::k8in16);
    uint32_t dwords[6]{};
    PackFetch(fetch, dwords);

    std::vector<uint8_t> mem(static_cast<size_t>(kHeight) * kGuestRowPitch, 0u);
    const uint16_t samples[4] = {
        static_cast<uint16_t>(31u | (0u << 5u) | (0u << 11u)),
        static_cast<uint16_t>(0u | (63u << 5u) | (0u << 11u)),
        static_cast<uint16_t>(0u | (0u << 5u) | (31u << 11u)),
        static_cast<uint16_t>(3u | (32u << 5u) | (16u << 11u)),
    };
    for (uint32_t y = 0u; y < kHeight; ++y) {
      for (uint32_t x = 0u; x < kWidth; ++x) {
        write_be16(mem, x, y, samples[(y * kWidth + x) & 3u]);
      }
    }

    TextureUploadCmd upload;
    CHECK(DecodeGuestTextureMip0(dwords, mem.data(), mem.size(), &upload));
    CHECK(upload.format == NativeTextureFormat::kR8G8B8A8Unorm);
    CHECK(upload.row_pitch_bytes == kWidth * 4u);
    CHECK(upload.pixels.size() == static_cast<size_t>(kWidth) * kHeight * 4u);

    const uint8_t* p0 = upload.pixels.data() + 0u;
    const uint8_t* p1 = upload.pixels.data() + 4u;
    const uint8_t* p2 = upload.pixels.data() + 8u;
    const uint8_t* p3 = upload.pixels.data() + 12u;
    CHECK(p0[0] == 255u && p0[1] == 0u && p0[2] == 0u && p0[3] == 255u);
    CHECK(p1[0] == 0u && p1[1] == 255u && p1[2] == 0u && p1[3] == 255u);
    CHECK(p2[0] == 0u && p2[1] == 0u && p2[2] == 255u && p2[3] == 255u);
    CHECK(p3[0] == Expand5To8(3u) && p3[1] == Expand6To8(32u) && p3[2] == Expand5To8(16u) &&
          p3[3] == 255u);
  }

  // k_4_4_4_4: bits 0..3 = X, 4..7 = Y, 8..11 = Z, 12..15 = W (each * 17)
  {
    rex::xenos::TextureFetch fetch = MakeBase2DFetch(
        rex::xenos::TextureFormat::k_4_4_4_4, kWidth, kHeight, 1u, false,
        rex::xenos::Endian::k8in16);
    uint32_t dwords[6]{};
    PackFetch(fetch, dwords);

    std::vector<uint8_t> mem(static_cast<size_t>(kHeight) * kGuestRowPitch, 0u);
    write_be16(mem, 0u, 0u, 0xF5A1u);
    write_be16(mem, 1u, 1u, 0x0C83u);

    TextureUploadCmd upload;
    CHECK(DecodeGuestTextureMip0(dwords, mem.data(), mem.size(), &upload));
    CHECK(upload.format == NativeTextureFormat::kR8G8B8A8Unorm);
    CHECK(upload.row_pitch_bytes == kWidth * 4u);

    const uint8_t* p0 = upload.pixels.data() + 0u;
    CHECK(p0[0] == 0x11u && p0[1] == 0xAAu && p0[2] == 0x55u && p0[3] == 0xFFu);
    const uint8_t* p1 = upload.pixels.data() + (static_cast<size_t>(kWidth) + 1u) * 4u;
    CHECK(p1[0] == 0x33u && p1[1] == 0x88u && p1[2] == 0xCCu && p1[3] == 0x00u);
  }

  // k_1_5_5_5: bits 0..4 = X, 5..9 = Y, 10..14 = Z, bit 15 = W (0 or 255)
  {
    rex::xenos::TextureFetch fetch = MakeBase2DFetch(
        rex::xenos::TextureFormat::k_1_5_5_5, kWidth, kHeight, 1u, false,
        rex::xenos::Endian::k8in16);
    uint32_t dwords[6]{};
    PackFetch(fetch, dwords);

    std::vector<uint8_t> mem(static_cast<size_t>(kHeight) * kGuestRowPitch, 0u);
    write_be16(mem, 0u, 0u, static_cast<uint16_t>(31u | (16u << 5u) | (3u << 10u) | (1u << 15u)));
    write_be16(mem, 1u, 0u, static_cast<uint16_t>(0u | (31u << 5u) | (15u << 10u) | (0u << 15u)));

    TextureUploadCmd upload;
    CHECK(DecodeGuestTextureMip0(dwords, mem.data(), mem.size(), &upload));
    CHECK(upload.format == NativeTextureFormat::kR8G8B8A8Unorm);
    CHECK(upload.row_pitch_bytes == kWidth * 4u);

    const uint8_t* p0 = upload.pixels.data() + 0u;
    CHECK(p0[0] == 255u && p0[1] == Expand5To8(16u) && p0[2] == Expand5To8(3u) && p0[3] == 255u);
    const uint8_t* p1 = upload.pixels.data() + 4u;
    CHECK(p1[0] == 0u && p1[1] == 255u && p1[2] == Expand5To8(15u) && p1[3] == 0u);
  }
}

void TestDescribeFormatMappingsAndKeys() {
  struct Case {
    rex::xenos::TextureFormat guest;
    NativeTextureFormat native;
    uint32_t expected_row_pitch;
  };
  const Case cases[] = {
      {rex::xenos::TextureFormat::k_8, NativeTextureFormat::kR8Unorm, 32u},
      {rex::xenos::TextureFormat::k_8_8, NativeTextureFormat::kR8G8Unorm, 64u},
      {rex::xenos::TextureFormat::k_8_8_8_8, NativeTextureFormat::kR8G8B8A8Unorm, 128u},
      {rex::xenos::TextureFormat::k_8_8_8_8_AS_16_16_16_16, NativeTextureFormat::kR8G8B8A8Unorm,
       128u},
      {rex::xenos::TextureFormat::k_8_8_8_8_A, NativeTextureFormat::kR8G8B8A8Unorm, 128u},
      {rex::xenos::TextureFormat::k_5_6_5, NativeTextureFormat::kR8G8B8A8Unorm, 128u},
      {rex::xenos::TextureFormat::k_1_5_5_5, NativeTextureFormat::kR8G8B8A8Unorm, 128u},
      {rex::xenos::TextureFormat::k_4_4_4_4, NativeTextureFormat::kR8G8B8A8Unorm, 128u},
      {rex::xenos::TextureFormat::k_DXT1, NativeTextureFormat::kBc1RgbaUnorm, 64u},
      {rex::xenos::TextureFormat::k_DXT1_AS_16_16_16_16, NativeTextureFormat::kBc1RgbaUnorm, 64u},
      {rex::xenos::TextureFormat::k_DXT2_3, NativeTextureFormat::kBc2RgbaUnorm, 128u},
      {rex::xenos::TextureFormat::k_DXT2_3_AS_16_16_16_16, NativeTextureFormat::kBc2RgbaUnorm,
       128u},
      {rex::xenos::TextureFormat::k_DXT4_5, NativeTextureFormat::kBc3RgbaUnorm, 128u},
      {rex::xenos::TextureFormat::k_DXT4_5_AS_16_16_16_16, NativeTextureFormat::kBc3RgbaUnorm,
       128u},
      {rex::xenos::TextureFormat::k_DXT5A, NativeTextureFormat::kBc4RUnorm, 64u},
      {rex::xenos::TextureFormat::k_DXN, NativeTextureFormat::kBc5RgUnorm, 128u},
  };

  for (const Case& c : cases) {
    rex::xenos::TextureFetch f =
        MakeBase2DFetch(c.guest, 32u, 32u, 1u, true, rex::xenos::Endian::k8in16, 2u);
    uint32_t dwords[6]{};
    PackFetch(f, dwords);
    DecodedTextureInfo info;
    CHECK(DescribeGuestTexture(dwords, &info));
    CHECK(info.format == c.native);
    CHECK(info.row_pitch_bytes == c.expected_row_pitch);
    CHECK(info.width == 32u);
    CHECK(info.height == 32u);
    CHECK(info.phys_base == (2u << 12u));
  }

  // Verify key changes when key fields change (format, dims, tiled, pitch, endianness, swizzle).
  rex::xenos::TextureFetch base = MakeBase2DFetch(
      rex::xenos::TextureFormat::k_8_8_8_8, 32u, 32u, 1u, true, rex::xenos::Endian::k8in32, 4u);
  uint32_t dwords[6]{};
  DecodedTextureInfo k_base, k_alt;
  PackFetch(base, dwords);
  CHECK(DescribeGuestTexture(dwords, &k_base));

  auto check_diff = [&](rex::xenos::TextureFetch alt) {
    PackFetch(alt, dwords);
    CHECK(DescribeGuestTexture(dwords, &k_alt));
    CHECK(k_alt.key != k_base.key);
  };
  {
    auto a = base;
    a.format = rex::xenos::TextureFormat::k_8_8_8_8_A;
    check_diff(a);
  }
  {
    auto a = base;
    a.format = rex::xenos::TextureFormat::k_5_6_5;
    check_diff(a);
  }
  {
    auto a = base;
    a.size_2d.width = 15u;
    check_diff(a);
  }
  {
    auto a = base;
    a.tiled = 0u;
    check_diff(a);
  }
  {
    auto a = base;
    a.pitch = 2u;
    check_diff(a);
  }
  {
    auto a = base;
    a.endianness = rex::xenos::Endian::kNone;
    check_diff(a);
  }
  {
    auto a = base;
    a.swizzle = REXGPU_SWIZZLE(B, G, R, A);
    check_diff(a);
  }
}

void TestDecodeInvalidAndOutOfBounds() {
  std::vector<uint8_t> phys_mem(16384u, 0u);
  TextureUploadCmd upload;
  DecodedTextureInfo info;

  rex::xenos::TextureFetch valid_linear = MakeBase2DFetch(
      rex::xenos::TextureFormat::k_8, 32u, 16u, 1u, false, rex::xenos::Endian::kNone, 0u);
  uint32_t valid_dwords[6]{};
  PackFetch(valid_linear, valid_dwords);

  // Null pointers.
  CHECK(!DescribeGuestTexture(nullptr, &info));
  CHECK(!DescribeGuestTexture(valid_dwords, nullptr));
  CHECK(!DecodeGuestTextureMip0(nullptr, phys_mem.data(), phys_mem.size(), &upload, &info));
  CHECK(!DecodeGuestTextureMip0(valid_dwords, nullptr, phys_mem.size(), &upload, &info));
  CHECK(!DecodeGuestTextureMip0(valid_dwords, phys_mem.data(), phys_mem.size(), nullptr, &info));

  // Invalid fetch constant types.
  for (auto bad_type : {rex::xenos::FetchConstantType::kInvalidTexture,
                        rex::xenos::FetchConstantType::kInvalidVertex,
                        rex::xenos::FetchConstantType::kVertex}) {
    auto f = valid_linear;
    f.type = bad_type;
    uint32_t d[6]{};
    PackFetch(f, d);
    CHECK(!DescribeGuestTexture(d, &info));
    CHECK(!DecodeGuestTextureMip0(d, phys_mem.data(), phys_mem.size(), &upload, &info));
  }

  // Unsupported format.
  for (auto bad_fmt : {rex::xenos::TextureFormat::k_32_32_32_32_FLOAT,
                       rex::xenos::TextureFormat::k_1, rex::xenos::TextureFormat::k_24_8}) {
    auto f = valid_linear;
    f.format = bad_fmt;
    uint32_t d[6]{};
    PackFetch(f, d);
    CHECK(!DescribeGuestTexture(d, &info));
    CHECK(!DecodeGuestTextureMip0(d, phys_mem.data(), phys_mem.size(), &upload, &info));
  }

  // phys_base beyond phys_mem_size.
  {
    auto f = valid_linear;
    f.base_address = 4u;  // 16384 == phys_mem.size()
    uint32_t d[6]{};
    PackFetch(f, d);
    CHECK(!DecodeGuestTextureMip0(d, phys_mem.data(), phys_mem.size(), &upload, &info));
  }

  // High address bits masked to 512 MB RAM and near top of range (no overflow).
  {
    auto f = valid_linear;
    f.base_address = 0x1FFFFu;  // 512 MB - 4 KB
    uint32_t d[6]{};
    PackFetch(f, d);
    CHECK(!DecodeGuestTextureMip0(d, phys_mem.data(), phys_mem.size(), &upload, &info));
  }

  // Linear phys_base + size > phys_mem_size (1 byte short).
  {
    // Linear 32x16 k_8: guest row stride 256 -> last visible byte at 15*256 + 32 = 3872.
    const size_t needed = 15u * 256u + 32u;
    CHECK(!DecodeGuestTextureMip0(valid_dwords, phys_mem.data(), needed - 1u, &upload, &info));
    CHECK(DecodeGuestTextureMip0(valid_dwords, phys_mem.data(), needed, &upload, &info));
  }

  // Tiled phys_base + size > phys_mem_size (1 byte short).
  {
    auto f = MakeBase2DFetch(rex::xenos::TextureFormat::k_8_8_8_8, 32u, 32u, 1u, true,
                             rex::xenos::Endian::k8in32, 1u);
    uint32_t d[6]{};
    PackFetch(f, d);
    const size_t needed = (1u << 12u) + rex::xenos::GetTiledAddressUpperBound2D(32u, 32u, 32u, 2u);
    CHECK(!DecodeGuestTextureMip0(d, phys_mem.data(), needed - 1u, &upload, &info));
    CHECK(DecodeGuestTextureMip0(d, phys_mem.data(), needed, &upload, &info));
  }

  // Linear pitch narrower than visible width must fail cleanly.
  {
    auto f = MakeBase2DFetch(rex::xenos::TextureFormat::k_8_8_8_8, 256u, 4u, 1u, false,
                             rex::xenos::Endian::k8in32, 0u);
    uint32_t d[6]{};
    PackFetch(f, d);
    CHECK(!DecodeGuestTextureMip0(d, phys_mem.data(), phys_mem.size(), &upload, &info));
  }

  // k16in32 swaps 16-bit halves cleanly without overreading (guards SDK CopySwapBlock bug).
  {
    auto f = MakeBase2DFetch(rex::xenos::TextureFormat::k_8_8_8_8, 4u, 1u, 1u, false,
                             rex::xenos::Endian::k16in32, 0u);
    uint32_t d[6]{};
    PackFetch(f, d);
    uint8_t small_mem[16] = {
        0x01u, 0x02u, 0x03u, 0x04u, 0x11u, 0x12u, 0x13u, 0x14u,
        0x21u, 0x22u, 0x23u, 0x24u, 0x31u, 0x32u, 0x33u, 0x34u,
    };
    CHECK(DecodeGuestTextureMip0(d, small_mem, sizeof(small_mem), &upload, &info));
    CHECK(upload.pixels.size() == 16u);
    CHECK(upload.pixels[0] == 0x03u && upload.pixels[1] == 0x04u &&
          upload.pixels[2] == 0x01u && upload.pixels[3] == 0x02u);
    CHECK(upload.pixels[12] == 0x33u && upload.pixels[13] == 0x34u &&
          upload.pixels[14] == 0x31u && upload.pixels[15] == 0x32u);
  }

  // Mip-only descriptor (mip_min_level > 0, base_address == 0, mip_address != 0) must not decode
  // phys_mem + 0 as mip 0.
  {
    auto f = valid_linear;
    f.mip_min_level = 1u;
    f.mip_max_level = 1u;
    f.base_address = 0u;
    f.mip_address = 2u;
    uint32_t d[6]{};
    PackFetch(f, d);
    CHECK(!DecodeGuestTextureMip0(d, phys_mem.data(), phys_mem.size(), &upload, &info));
  }

  // Base-resident descriptor with mip_min_level > 0 (e.g. D3DSAMP_MAXMIPLEVEL clamp via
  // sub_82758318: base_address != 0, mip_address == 0, mip_max_level == 0) must describe and
  // decode from phys_base cleanly without failing or tripping SDK REX_ASSERT_ALWAYS.
  {
    auto f = valid_linear;
    f.mip_min_level = 1u;
    f.mip_max_level = 0u;
    f.base_address = 1u;
    f.mip_address = 0u;
    uint32_t d[6]{};
    PackFetch(f, d);
    std::vector<uint8_t> mem(4096u + 16u * 256u, 0x5Au);
    DecodedTextureInfo min_info;
    CHECK(DescribeGuestTexture(d, &min_info));
    CHECK(min_info.phys_base == 4096u);
    TextureUploadCmd min_upload;
    CHECK(DecodeGuestTextureMip0(d, mem.data(), mem.size(), &min_upload, &min_info));
    CHECK(min_upload.pixels[0] == 0x5Au);

    // Chained/aliased/zero-base descriptors with mip_min_level > 0 must be rejected.
    const struct {
      uint32_t base_addr;
      uint32_t mip_addr;
      uint32_t mip_max;
    } kBadMipMinCases[] = {
        {1u, 1u, 2u},
        {0u, 0u, 0u},
        {1u, 2u, 0u},
    };
    for (const auto& c : kBadMipMinCases) {
      auto bad = valid_linear;
      bad.mip_min_level = 1u;
      bad.base_address = c.base_addr;
      bad.mip_address = c.mip_addr;
      bad.mip_max_level = c.mip_max;
      uint32_t bd[6]{};
      PackFetch(bad, bd);
      DecodedTextureInfo bad_info;
      TextureUploadCmd bad_upload;
      CHECK(!DescribeGuestTexture(bd, &bad_info));
      CHECK(!DecodeGuestTextureMip0(bd, mem.data(), mem.size(), &bad_upload, &bad_info));
    }
  }

  // Incompatible tiled sub-word endian modes must fail cleanly instead of copying unswapped bytes.
  {
    struct BadTiledEndian {
      rex::xenos::TextureFormat fmt;
      rex::xenos::Endian endian;
    };
    const BadTiledEndian bad_cases[] = {
        {rex::xenos::TextureFormat::k_8, rex::xenos::Endian::k8in16},
        {rex::xenos::TextureFormat::k_8, rex::xenos::Endian::k8in32},
        {rex::xenos::TextureFormat::k_8, rex::xenos::Endian::k16in32},
        {rex::xenos::TextureFormat::k_8_8, rex::xenos::Endian::k8in32},
        {rex::xenos::TextureFormat::k_5_6_5, rex::xenos::Endian::k16in32},
    };
    for (const BadTiledEndian& bc : bad_cases) {
      auto f = MakeBase2DFetch(bc.fmt, 32u, 32u, 1u, true, bc.endian, 0u);
      uint32_t d[6]{};
      PackFetch(f, d);
      CHECK(!DecodeGuestTextureMip0(d, phys_mem.data(), phys_mem.size(), &upload, &info));
    }

    // Compatible tiled endian modes still succeed.
    {
      auto f = MakeBase2DFetch(rex::xenos::TextureFormat::k_8, 32u, 32u, 1u, true,
                               rex::xenos::Endian::kNone, 0u);
      uint32_t d[6]{};
      PackFetch(f, d);
      CHECK(DecodeGuestTextureMip0(d, phys_mem.data(), phys_mem.size(), &upload, &info));
    }
    {
      auto f = MakeBase2DFetch(rex::xenos::TextureFormat::k_5_6_5, 32u, 32u, 1u, true,
                               rex::xenos::Endian::k8in16, 0u);
      uint32_t d[6]{};
      PackFetch(f, d);
      CHECK(DecodeGuestTextureMip0(d, phys_mem.data(), phys_mem.size(), &upload, &info));
    }
  }
}

void TestDecodeHdrAndPackedAndCompressedExtFormats() {
  // k_16_16_16_16_FLOAT linear (8 bytes/texel, k16in32 or k8in16).
  {
    constexpr uint32_t kW = 8u;
    constexpr uint32_t kH = 2u;
    constexpr uint32_t kGuestRowPitch = 256u;
    rex::xenos::TextureFetch f = MakeBase2DFetch(
        rex::xenos::TextureFormat::k_16_16_16_16_FLOAT, kW, kH, 1u, false,
        rex::xenos::Endian::k8in16, 0u);
    uint32_t d[6]{};
    PackFetch(f, d);
    std::vector<uint8_t> mem(static_cast<size_t>(kH) * kGuestRowPitch, 0u);
    const uint16_t vals[4] = {0x3C00u, 0x4000u, 0x3800u, 0xBC00u};  // 1.0, 2.0, 0.5, -1.0
    for (uint32_t c = 0u; c < 4u; ++c) {
      mem[c * 2u + 0u] = static_cast<uint8_t>((vals[c] >> 8u) & 0xFFu);
      mem[c * 2u + 1u] = static_cast<uint8_t>(vals[c] & 0xFFu);
    }
    TextureUploadCmd upload;
    DecodedTextureInfo info;
    CHECK(DecodeGuestTextureMip0(d, mem.data(), mem.size(), &upload, &info));
    CHECK(upload.format == NativeTextureFormat::kR16G16B16A16Float);
    CHECK(upload.dimension == NativeTextureDimension::k2D);
    CHECK(upload.depth_or_layers == 1u);
    CHECK(upload.row_pitch_bytes == kW * 8u);
    CHECK(upload.pixels.size() == static_cast<size_t>(kW) * kH * 8u);
    uint16_t out_vals[4]{};
    std::memcpy(out_vals, upload.pixels.data(), sizeof(out_vals));
    CHECK(out_vals[0] == 0x3C00u && out_vals[1] == 0x4000u && out_vals[2] == 0x3800u &&
          out_vals[3] == 0xBC00u);
  }

  // k_16_16_16_16_FLOAT tiled (8 bytes/texel, k8in16).
  {
    constexpr uint32_t kW = 4u;
    constexpr uint32_t kH = 4u;
    rex::xenos::TextureFetch f = MakeBase2DFetch(
        rex::xenos::TextureFormat::k_16_16_16_16_FLOAT, kW, kH, 1u, true,
        rex::xenos::Endian::k8in16, 0u);
    uint32_t d[6]{};
    PackFetch(f, d);
    const uint32_t ub = rex::xenos::GetTiledAddressUpperBound2D(kW, kH, 32u, 3u);
    std::vector<uint8_t> mem(ub, 0u);
    for (uint32_t y = 0u; y < kH; ++y) {
      for (uint32_t x = 0u; x < kW; ++x) {
        const int32_t off =
            rex::xenos::GetTiledOffset2D(static_cast<int32_t>(x), static_cast<int32_t>(y), 32u, 3u);
        CHECK(off >= 0 && static_cast<uint32_t>(off) + 8u <= ub);
        const uint16_t r = static_cast<uint16_t>(0x3C00u + x);
        const uint16_t g = static_cast<uint16_t>(0x4000u + y);
        uint8_t* p = mem.data() + off;
        p[0] = static_cast<uint8_t>(r >> 8u);
        p[1] = static_cast<uint8_t>(r & 0xFFu);
        p[2] = static_cast<uint8_t>(g >> 8u);
        p[3] = static_cast<uint8_t>(g & 0xFFu);
      }
    }
    TextureUploadCmd upload;
    CHECK(DecodeGuestTextureMip0(d, mem.data(), mem.size(), &upload));
    CHECK(upload.format == NativeTextureFormat::kR16G16B16A16Float);
    uint16_t px[4]{};
    std::memcpy(px, upload.pixels.data() + (static_cast<size_t>(2u) * kW + 3u) * 8u, sizeof(px));
    CHECK(px[0] == 0x3C03u && px[1] == 0x4002u);
  }

  // k_32_FLOAT linear (k8in32).
  {
    constexpr uint32_t kW = 4u;
    constexpr uint32_t kH = 2u;
    constexpr uint32_t kGuestRowPitch = 256u;
    rex::xenos::TextureFetch f = MakeBase2DFetch(
        rex::xenos::TextureFormat::k_32_FLOAT, kW, kH, 1u, false, rex::xenos::Endian::k8in32, 0u);
    uint32_t d[6]{};
    PackFetch(f, d);
    std::vector<uint8_t> mem(static_cast<size_t>(kH) * kGuestRowPitch, 0u);
    const uint32_t expected_bits = 0x3FC00000u;  // 1.5f
    mem[0] = static_cast<uint8_t>((expected_bits >> 24u) & 0xFFu);
    mem[1] = static_cast<uint8_t>((expected_bits >> 16u) & 0xFFu);
    mem[2] = static_cast<uint8_t>((expected_bits >> 8u) & 0xFFu);
    mem[3] = static_cast<uint8_t>(expected_bits & 0xFFu);
    TextureUploadCmd upload;
    CHECK(DecodeGuestTextureMip0(d, mem.data(), mem.size(), &upload));
    CHECK(upload.format == NativeTextureFormat::kR32Float);
    CHECK(upload.row_pitch_bytes == kW * 4u);
    uint32_t got_bits = 0u;
    std::memcpy(&got_bits, upload.pixels.data(), sizeof(got_bits));
    CHECK(got_bits == expected_bits);
  }

  // k_2_10_10_10 linear (k8in32) -> kR10G10B10A2Unorm.
  {
    rex::xenos::TextureFetch f = MakeBase2DFetch(
        rex::xenos::TextureFormat::k_2_10_10_10, 4u, 1u, 1u, false, rex::xenos::Endian::k8in32, 0u);
    uint32_t d[6]{};
    PackFetch(f, d);
    const uint32_t word = (0x3FFu << 0u) | (0x200u << 10u) | (0x100u << 20u) | (3u << 30u);
    std::vector<uint8_t> mem(256u, 0u);
    mem[0] = static_cast<uint8_t>((word >> 24u) & 0xFFu);
    mem[1] = static_cast<uint8_t>((word >> 16u) & 0xFFu);
    mem[2] = static_cast<uint8_t>((word >> 8u) & 0xFFu);
    mem[3] = static_cast<uint8_t>(word & 0xFFu);
    TextureUploadCmd upload;
    CHECK(DecodeGuestTextureMip0(d, mem.data(), mem.size(), &upload));
    CHECK(upload.format == NativeTextureFormat::kR10G10B10A2Unorm);
    uint32_t got = 0u;
    std::memcpy(&got, upload.pixels.data(), sizeof(got));
    CHECK(got == word);
  }

  // k_16_FLOAT, k_16_16_FLOAT, k_16_16, k_16_16_16_16, k_8_8_8_8_GAMMA_EDRAM mappings.
  {
    const struct {
      rex::xenos::TextureFormat guest;
      NativeTextureFormat native;
      uint32_t bpp;
    } cases[] = {
        {rex::xenos::TextureFormat::k_16_FLOAT, NativeTextureFormat::kR16Float, 2u},
        {rex::xenos::TextureFormat::k_16_16_FLOAT, NativeTextureFormat::kR16G16Float, 4u},
        {rex::xenos::TextureFormat::k_16_16, NativeTextureFormat::kR16G16Unorm, 4u},
        {rex::xenos::TextureFormat::k_16_16_16_16, NativeTextureFormat::kR16G16B16A16Unorm, 8u},
        {rex::xenos::TextureFormat::k_8_8_8_8_GAMMA_EDRAM, NativeTextureFormat::kR8G8B8A8Unorm, 4u},
    };
    for (const auto& c : cases) {
      rex::xenos::TextureFetch f =
          MakeBase2DFetch(c.guest, 8u, 8u, 1u, false, rex::xenos::Endian::kNone, 0u);
      uint32_t d[6]{};
      PackFetch(f, d);
      DecodedTextureInfo info;
      CHECK(DescribeGuestTexture(d, &info));
      CHECK(info.format == c.native);
      CHECK(info.row_pitch_bytes == 8u * c.bpp);
    }
  }

  // k_CTX1 -> kR8G8Unorm (4x4 block with endpoints g0=0, r0=255, g1=128, r1=0, selector=0/1).
  // Also verifies k16in32 does not trigger SDK CopySwapBlock overflow.
  {
    rex::xenos::TextureFetch f = MakeBase2DFetch(
        rex::xenos::TextureFormat::k_CTX1, 4u, 4u, 1u, false, rex::xenos::Endian::k8in16, 0u);
    uint32_t d[6]{};
    PackFetch(f, d);
    // Logical host CTX1 bytes: {g0=0x20, r0=0xF0, g1=0x80, r1=0x30, xx=0x00000004 (texel 0->0, texel 1->1)}.
    // Under k8in16 each 16-bit halfword is byte-swapped in guest RAM.
    const uint8_t logical[8] = {0x20u, 0xF0u, 0x80u, 0x30u, 0x04u, 0x00u, 0x00u, 0x00u};
    std::vector<uint8_t> mem(256u, 0u);
    for (size_t i = 0u; i < 8u; ++i) {
      mem[i] = logical[i ^ 1u];
    }
    TextureUploadCmd upload;
    CHECK(DecodeGuestTextureMip0(d, mem.data(), mem.size(), &upload));
    CHECK(upload.format == NativeTextureFormat::kR8G8Unorm);
    CHECK(upload.row_pitch_bytes == 8u);
    CHECK(upload.pixels.size() == 32u);
    CHECK(upload.pixels[0] == 0xF0u && upload.pixels[1] == 0x20u);  // texel 0: (r0, g0)
    CHECK(upload.pixels[2] == 0x30u && upload.pixels[3] == 0x80u);  // texel 1: (r1, g1)

    // Safe under k16in32 too (guards SDK CopySwapBlock bug).
    f.endianness = rex::xenos::Endian::k16in32;
    PackFetch(f, d);
    CHECK(DecodeGuestTextureMip0(d, mem.data(), mem.size(), &upload));
  }

  // k_DXT3A -> kR8Unorm (expand 4-bit alpha a -> (a << 4) | a).
  {
    rex::xenos::TextureFetch f = MakeBase2DFetch(
        rex::xenos::TextureFormat::k_DXT3A, 4u, 4u, 1u, false, rex::xenos::Endian::k8in16, 0u);
    uint32_t d[6]{};
    PackFetch(f, d);
    // Row 0 logical LE word = 0xF840 (texels: 0, 4, 8, 15). Under k8in16: bytes [0xF8, 0x40].
    std::vector<uint8_t> mem(256u, 0u);
    mem[0] = 0xF8u;
    mem[1] = 0x40u;
    TextureUploadCmd upload;
    CHECK(DecodeGuestTextureMip0(d, mem.data(), mem.size(), &upload));
    CHECK(upload.format == NativeTextureFormat::kR8Unorm);
    CHECK(upload.row_pitch_bytes == 4u);
    CHECK(upload.pixels.size() == 16u);
    CHECK(upload.pixels[0] == 0x00u);
    CHECK(upload.pixels[1] == 0x44u);
    CHECK(upload.pixels[2] == 0x88u);
    CHECK(upload.pixels[3] == 0xFFu);
  }
}

void TestDecodeCubeAnd3D() {
  // Cube texture: 6 faces stacked contiguously with depth_or_layers == 6.
  {
    constexpr uint32_t kW = 4u;
    constexpr uint32_t kH = 4u;
    constexpr uint32_t kGuestRowPitch = 256u;
    constexpr uint32_t kFaceStride = 256u * 32u;  // 8192 bytes (4KB aligned)
    rex::xenos::TextureFetch f = MakeBase2DFetch(
        rex::xenos::TextureFormat::k_8_8_8_8, kW, kH, 1u, false, rex::xenos::Endian::kNone, 0u);
    f.dimension = rex::xenos::DataDimension::kCube;
    f.size_2d.stack_depth = 5u;
    uint32_t d[6]{};
    PackFetch(f, d);

    std::vector<uint8_t> mem(6u * kFaceStride, 0u);
    for (uint32_t face = 0u; face < 6u; ++face) {
      uint8_t* dst = mem.data() + static_cast<size_t>(face) * kFaceStride;
      dst[0] = static_cast<uint8_t>(0x10u + face);
      dst[1] = 0x22u;
      dst[2] = 0x33u;
      dst[3] = 0xFFu;
      // Also write last pixel (3,3) of face 5 to verify full extent.
      uint8_t* last = dst + 3u * kGuestRowPitch + 3u * 4u;
      last[0] = static_cast<uint8_t>(0xA0u + face);
      last[3] = 0xFFu;
    }

    TextureUploadCmd upload;
    DecodedTextureInfo info;
    CHECK(DecodeGuestTextureMip0(d, mem.data(), mem.size(), &upload, &info));
    CHECK(upload.dimension == NativeTextureDimension::kCube);
    CHECK(upload.depth_or_layers == 6u);
    CHECK(upload.slice_pitch_bytes == kW * kH * 4u);
    CHECK(upload.pixels.size() == 6u * kW * kH * 4u);
    CHECK(info.dimension == NativeTextureDimension::kCube);
    CHECK(info.depth_or_layers == 6u);
    for (uint32_t face = 0u; face < 6u; ++face) {
      const uint8_t* px = upload.pixels.data() + static_cast<size_t>(face) * upload.slice_pitch_bytes;
      CHECK(px[0] == static_cast<uint8_t>(0x10u + face) && px[1] == 0x22u && px[2] == 0x33u &&
            px[3] == 0xFFu);
      const uint8_t* last = px + (3u * kW + 3u) * 4u;
      CHECK(last[0] == static_cast<uint8_t>(0xA0u + face) && last[3] == 0xFFu);
    }

    // Reject stack_depth != 5.
    f.size_2d.stack_depth = 4u;
    PackFetch(f, d);
    CHECK(!DescribeGuestTexture(d, &info));
    CHECK(!DecodeGuestTextureMip0(d, mem.data(), mem.size(), &upload, &info));
  }

  // 3D untiled 4x4x4 texture (11-bit width/height, 10-bit depth).
  {
    constexpr uint32_t kW = 4u;
    constexpr uint32_t kH = 4u;
    constexpr uint32_t kD = 4u;
    constexpr uint32_t kGuestRowPitch = 256u;
    constexpr uint32_t kZStride = 256u * 32u;
    rex::xenos::TextureFetch f{};
    f.type = rex::xenos::FetchConstantType::kTexture;
    f.dimension = rex::xenos::DataDimension::k3D;
    f.format = rex::xenos::TextureFormat::k_8_8_8_8;
    f.tiled = 0u;
    f.endianness = rex::xenos::Endian::kNone;
    f.pitch = 1u;
    f.base_address = 0u;
    f.size_3d.width = kW - 1u;
    f.size_3d.height = kH - 1u;
    f.size_3d.depth = kD - 1u;
    f.swizzle = REXGPU_SWIZZLE(R, G, B, A);
    uint32_t d[6]{};
    PackFetch(f, d);

    std::vector<uint8_t> mem(static_cast<size_t>(kD) * kZStride, 0u);
    for (uint32_t z = 0u; z < kD; ++z) {
      for (uint32_t y = 0u; y < kH; ++y) {
        for (uint32_t x = 0u; x < kW; ++x) {
          uint8_t* p = mem.data() + static_cast<size_t>(z) * kZStride +
                       static_cast<size_t>(y) * kGuestRowPitch + x * 4u;
          p[0] = static_cast<uint8_t>(x * 40u);
          p[1] = static_cast<uint8_t>(y * 40u);
          p[2] = static_cast<uint8_t>(z * 40u);
          p[3] = 0xFFu;
        }
      }
    }

    TextureUploadCmd upload;
    DecodedTextureInfo info;
    CHECK(DecodeGuestTextureMip0(d, mem.data(), mem.size(), &upload, &info));
    CHECK(upload.dimension == NativeTextureDimension::k3D);
    CHECK(upload.width == kW && upload.height == kH && upload.depth_or_layers == kD);
    CHECK(upload.slice_pitch_bytes == kW * kH * 4u);
    CHECK(upload.pixels.size() == kW * kH * kD * 4u);
    CHECK(info.dimension == NativeTextureDimension::k3D);
    CHECK(info.depth_or_layers == kD);
    for (uint32_t z = 0u; z < kD; ++z) {
      for (uint32_t y = 0u; y < kH; ++y) {
        for (uint32_t x = 0u; x < kW; ++x) {
          const uint8_t* p = upload.pixels.data() +
                             static_cast<size_t>(z) * upload.slice_pitch_bytes +
                             (static_cast<size_t>(y) * kW + x) * 4u;
          CHECK(p[0] == static_cast<uint8_t>(x * 40u) && p[1] == static_cast<uint8_t>(y * 40u) &&
                p[2] == static_cast<uint8_t>(z * 40u) && p[3] == 0xFFu);
        }
      }
    }

    // Reject oversized 3D axis (> 256).
    f.size_3d.width = 256u;  // 257 > 256
    PackFetch(f, d);
    CHECK(!DescribeGuestTexture(d, &info));
  }

  // 3D tiled 4x4x4 texture (k8in32).
  {
    constexpr uint32_t kW = 4u;
    constexpr uint32_t kH = 4u;
    constexpr uint32_t kD = 4u;
    rex::xenos::TextureFetch f{};
    f.type = rex::xenos::FetchConstantType::kTexture;
    f.dimension = rex::xenos::DataDimension::k3D;
    f.format = rex::xenos::TextureFormat::k_8_8_8_8;
    f.tiled = 1u;
    f.endianness = rex::xenos::Endian::k8in32;
    f.pitch = 1u;
    f.base_address = 0u;
    f.size_3d.width = kW - 1u;
    f.size_3d.height = kH - 1u;
    f.size_3d.depth = kD - 1u;
    f.swizzle = REXGPU_SWIZZLE(R, G, B, A);
    uint32_t d[6]{};
    PackFetch(f, d);

    const uint32_t ub = rex::xenos::GetTiledAddressUpperBound3D(kW, kH, kD, 32u, 32u, 2u);
    std::vector<uint8_t> mem(ub, 0u);
    for (uint32_t z = 0u; z < kD; ++z) {
      for (uint32_t y = 0u; y < kH; ++y) {
        for (uint32_t x = 0u; x < kW; ++x) {
          const int32_t off = rex::xenos::GetTiledOffset3D(
              static_cast<int32_t>(x), static_cast<int32_t>(y), static_cast<int32_t>(z), 32u, 32u,
              2u);
          CHECK(off >= 0 && static_cast<uint32_t>(off) + 4u <= ub);
          uint8_t* p = mem.data() + off;
          // BE word [A, B, G, R] -> k8in32 host [R, G, B, A].
          p[0] = 0xFFu;
          p[1] = static_cast<uint8_t>(z * 50u + 5u);
          p[2] = static_cast<uint8_t>(y * 50u + 3u);
          p[3] = static_cast<uint8_t>(x * 50u + 1u);
        }
      }
    }

    TextureUploadCmd upload;
    CHECK(DecodeGuestTextureMip0(d, mem.data(), mem.size(), &upload));
    CHECK(upload.dimension == NativeTextureDimension::k3D);
    CHECK(upload.depth_or_layers == kD);
    for (uint32_t z = 0u; z < kD; ++z) {
      for (uint32_t y = 0u; y < kH; ++y) {
        for (uint32_t x = 0u; x < kW; ++x) {
          const uint8_t* p = upload.pixels.data() +
                             static_cast<size_t>(z) * upload.slice_pitch_bytes +
                             (static_cast<size_t>(y) * kW + x) * 4u;
          CHECK(p[0] == static_cast<uint8_t>(x * 50u + 1u) &&
                p[1] == static_cast<uint8_t>(y * 50u + 3u) &&
                p[2] == static_cast<uint8_t>(z * 50u + 5u) && p[3] == 0xFFu);
        }
      }
    }
  }

  // Mipmapped 3D texture with mip_min_level == 0 and mip_max_level > 0 decodes mip 0 cleanly.
  {
    rex::xenos::TextureFetch f{};
    f.type = rex::xenos::FetchConstantType::kTexture;
    f.dimension = rex::xenos::DataDimension::k3D;
    f.format = rex::xenos::TextureFormat::k_8_8_8_8;
    f.tiled = 0u;
    f.endianness = rex::xenos::Endian::kNone;
    f.pitch = 1u;
    f.base_address = 1u;
    f.mip_address = 16u;
    f.mip_min_level = 0u;
    f.mip_max_level = 2u;
    f.size_3d.width = 3u;
    f.size_3d.height = 3u;
    f.size_3d.depth = 3u;
    f.swizzle = REXGPU_SWIZZLE(R, G, B, A);
    uint32_t d[6]{};
    PackFetch(f, d);
    std::vector<uint8_t> mem(4096u + 4u * 256u * 32u, 0xABu);
    TextureUploadCmd upload;
    CHECK(DecodeGuestTextureMip0(d, mem.data(), mem.size(), &upload));
    CHECK(upload.pixels[0] == 0xABu);
  }

  // Linear k3D with depth == 1 (size_3d.depth == 0) must not divide by zero.
  {
    constexpr uint32_t kW = 4u;
    constexpr uint32_t kH = 4u;
    constexpr uint32_t kD = 1u;
    constexpr uint32_t kGuestRowPitch = 256u;
    constexpr size_t kNeeded = static_cast<size_t>(kH - 1u) * kGuestRowPitch + kW * 4u;
    rex::xenos::TextureFetch f{};
    f.type = rex::xenos::FetchConstantType::kTexture;
    f.dimension = rex::xenos::DataDimension::k3D;
    f.format = rex::xenos::TextureFormat::k_8_8_8_8;
    f.tiled = 0u;
    f.endianness = rex::xenos::Endian::kNone;
    f.pitch = 1u;
    f.base_address = 0u;
    f.size_3d.width = kW - 1u;
    f.size_3d.height = kH - 1u;
    f.size_3d.depth = 0u;
    f.swizzle = REXGPU_SWIZZLE(R, G, B, A);
    uint32_t d[6]{};
    PackFetch(f, d);

    std::vector<uint8_t> mem(kNeeded, 0u);
    for (uint32_t y = 0u; y < kH; ++y) {
      for (uint32_t x = 0u; x < kW; ++x) {
        uint8_t* p = mem.data() + static_cast<size_t>(y) * kGuestRowPitch + x * 4u;
        p[0] = static_cast<uint8_t>(x * 31u + 7u);
        p[1] = static_cast<uint8_t>(y * 47u + 11u);
        p[2] = static_cast<uint8_t>(x ^ y);
        p[3] = 0xFEu;
      }
    }

    DecodedTextureInfo info;
    CHECK(DescribeGuestTexture(d, &info));
    CHECK(info.dimension == NativeTextureDimension::k3D);
    CHECK(info.width == kW && info.height == kH && info.depth_or_layers == kD);
    CHECK(info.row_pitch_bytes == kW * 4u);

    TextureUploadCmd upload;
    CHECK(DecodeGuestTextureMip0(d, mem.data(), mem.size(), &upload, &info));
    CHECK(upload.dimension == NativeTextureDimension::k3D);
    CHECK(upload.width == kW && upload.height == kH && upload.depth_or_layers == kD);
    CHECK(upload.slice_pitch_bytes == kW * kH * 4u);
    CHECK(upload.pixels.size() == kW * kH * 4u);
    for (uint32_t y = 0u; y < kH; ++y) {
      for (uint32_t x = 0u; x < kW; ++x) {
        const uint8_t* p = upload.pixels.data() + (static_cast<size_t>(y) * kW + x) * 4u;
        CHECK(p[0] == static_cast<uint8_t>(x * 31u + 7u) &&
              p[1] == static_cast<uint8_t>(y * 47u + 11u) &&
              p[2] == static_cast<uint8_t>(x ^ y) && p[3] == 0xFEu);
      }
    }
    CHECK(!DecodeGuestTextureMip0(d, mem.data(), mem.size() - 1u, &upload, &info));
  }
}

void TestSignedSnormFormatsAndKeys() {
  struct Case {
    rex::xenos::TextureFormat guest;
    NativeTextureFormat unorm;
    NativeTextureFormat snorm;
  };
  const Case cases[] = {
      {rex::xenos::TextureFormat::k_8, NativeTextureFormat::kR8Unorm, NativeTextureFormat::kR8Snorm},
      {rex::xenos::TextureFormat::k_8_8, NativeTextureFormat::kR8G8Unorm,
       NativeTextureFormat::kR8G8Snorm},
      {rex::xenos::TextureFormat::k_8_8_8_8, NativeTextureFormat::kR8G8B8A8Unorm,
       NativeTextureFormat::kR8G8B8A8Snorm},
      {rex::xenos::TextureFormat::k_16_16, NativeTextureFormat::kR16G16Unorm,
       NativeTextureFormat::kR16G16Snorm},
      {rex::xenos::TextureFormat::k_16_16_16_16, NativeTextureFormat::kR16G16B16A16Unorm,
       NativeTextureFormat::kR16G16B16A16Snorm},
      {rex::xenos::TextureFormat::k_CTX1, NativeTextureFormat::kR8G8Unorm,
       NativeTextureFormat::kR8G8Snorm},
  };
  for (const Case& c : cases) {
    rex::xenos::TextureFetch f =
        MakeBase2DFetch(c.guest, 4u, 4u, 1u, false, rex::xenos::Endian::kNone, 0u);
    uint32_t d[6]{};
    PackFetch(f, d);
    DecodedTextureInfo u_info;
    CHECK(DescribeGuestTexture(d, &u_info));
    CHECK(u_info.format == c.unorm);

    f.sign_x = rex::xenos::TextureSign::kSigned;
    f.sign_y = rex::xenos::TextureSign::kSigned;
    f.sign_z = rex::xenos::TextureSign::kSigned;
    f.sign_w = rex::xenos::TextureSign::kSigned;
    PackFetch(f, d);
    DecodedTextureInfo s_info;
    CHECK(DescribeGuestTexture(d, &s_info));
    CHECK(s_info.format == c.snorm);
    CHECK(s_info.key != u_info.key);
  }

  // Mixed-channel signedness on k_8_8_8_8 stays UNORM (shader handles per-channel sign) with distinct key.
  {
    rex::xenos::TextureFetch f = MakeBase2DFetch(
        rex::xenos::TextureFormat::k_8_8_8_8, 4u, 4u, 1u, false, rex::xenos::Endian::kNone, 0u);
    uint32_t d[6]{};
    PackFetch(f, d);
    DecodedTextureInfo u_info;
    CHECK(DescribeGuestTexture(d, &u_info));

    f.sign_x = rex::xenos::TextureSign::kSigned;
    f.sign_y = rex::xenos::TextureSign::kSigned;
    f.sign_z = rex::xenos::TextureSign::kSigned;
    f.sign_w = rex::xenos::TextureSign::kUnsigned;
    PackFetch(f, d);
    DecodedTextureInfo m_info;
    CHECK(DescribeGuestTexture(d, &m_info));
    CHECK(m_info.format == NativeTextureFormat::kR8G8B8A8Unorm);
    CHECK(m_info.key != u_info.key);
  }

  // DecodeGuestTextureMip0 preserves raw two's-complement bytes for k_8_8 SNORM.
  {
    rex::xenos::TextureFetch f = MakeBase2DFetch(
        rex::xenos::TextureFormat::k_8_8, 4u, 2u, 1u, false, rex::xenos::Endian::kNone, 0u);
    f.sign_x = rex::xenos::TextureSign::kSigned;
    f.sign_y = rex::xenos::TextureSign::kSigned;
    uint32_t d[6]{};
    PackFetch(f, d);
    std::vector<uint8_t> mem(2u * 256u, 0u);
    mem[0] = 0x80u;  // -128
    mem[1] = 0x7Fu;  // +127
    TextureUploadCmd upload;
    DecodedTextureInfo info;
    CHECK(DecodeGuestTextureMip0(d, mem.data(), mem.size(), &upload, &info));
    CHECK(upload.format == NativeTextureFormat::kR8G8Snorm);
    CHECK(upload.pixels[0] == 0x80u && upload.pixels[1] == 0x7Fu);
  }
}

}  // namespace

int main() {
  TestDecodeLinearK8();
  TestDecodeTiledK8888();
  TestDecodeTiledDxt1();
  TestDecode16BitFormats();
  TestDescribeFormatMappingsAndKeys();
  TestDecodeInvalidAndOutOfBounds();
  TestDecodeHdrAndPackedAndCompressedExtFormats();
  TestDecodeCubeAnd3D();
  TestSignedSnormFormatsAndKeys();
  if (g_failures != 0) {
    std::printf("FAILED: %d checks, %d failures\n", g_checks, g_failures);
    return 1;
  }
  std::printf("PASSED: %d checks, 0 failures\n", g_checks);
  return 0;
}
