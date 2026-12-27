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

}  // namespace

int main() {
  TestDecodeLinearK8();
  TestDecodeTiledK8888();
  TestDecodeTiledDxt1();
  TestDecode16BitFormats();
  TestDescribeFormatMappingsAndKeys();
  TestDecodeInvalidAndOutOfBounds();
  if (g_failures != 0) {
    std::printf("FAILED: %d checks, %d failures\n", g_checks, g_failures);
    return 1;
  }
  std::printf("PASSED: %d checks, 0 failures\n", g_checks);
  return 0;
}
