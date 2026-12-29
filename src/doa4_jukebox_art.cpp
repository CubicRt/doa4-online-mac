#include "doa4_jukebox_art.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>

#include "doa4_durable.h"
#include "doa4_jukebox_containers.h"
#include "doa4_utf8.h"
#include "doa4_xdvdfs.h"
#include "miniz.h"

namespace doa4::jukebox_art {

namespace fs = std::filesystem;
namespace containers = doa4::jukebox::containers;
using doa4::jukebox::Game;
using doa4::jukebox::GameKey;

namespace {

constexpr int kCardSize = 512;
constexpr uint32_t kMaxTexDim = 4096u;
constexpr uint64_t kMaxAfsEntryBytes = 32ull * 1024ull * 1024ull;
constexpr uint64_t kMaxXbeBytes = 32ull * 1024ull * 1024ull;
constexpr uint64_t kMaxXtImageBytes = 1024ull * 1024ull;

uint16_t ReadLe16(const uint8_t* p) noexcept {
  return static_cast<uint16_t>(uint32_t(p[0]) | (uint32_t(p[1]) << 8));
}

uint32_t ReadLe32(const uint8_t* p) noexcept {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

uint32_t ReadBe32(const uint8_t* p) noexcept {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

void AppendBe32(std::vector<uint8_t>& out, uint32_t v) {
  out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
  out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
  out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
  out.push_back(static_cast<uint8_t>(v & 0xFFu));
}

void AppendPngChunk(std::vector<uint8_t>& out, const char type[4], std::span<const uint8_t> data) {
  AppendBe32(out, static_cast<uint32_t>(data.size()));
  const size_t type_pos = out.size();
  out.insert(out.end(), type, type + 4);
  out.insert(out.end(), data.begin(), data.end());
  mz_ulong crc = mz_crc32(MZ_CRC32_INIT, out.data() + type_pos, 4u + data.size());
  AppendBe32(out, static_cast<uint32_t>(crc));
}

bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

fs::path FindChildCaseInsensitive(const fs::path& dir, std::string_view name) {
  const fs::path exact = dir / doa4::PathFromUtf8(name);
  std::error_code ec;
  if (fs::exists(exact, ec) && !ec) return exact;

  ec.clear();
  if (!fs::is_directory(dir, ec) || ec) return {};
  for (const auto& entry : fs::directory_iterator(dir, ec)) {
    if (ec) break;
    const std::string entry_name = doa4::Utf8(entry.path().filename());
    if (EqualsIgnoreCaseAscii(entry_name, name)) return entry.path();
  }
  return {};
}

fs::path FindRelPathCaseInsensitive(const fs::path& root, std::string_view rel_path) {
  fs::path cur = root;
  size_t pos = 0u;
  while (pos < rel_path.size()) {
    const size_t slash = rel_path.find('/', pos);
    const std::string_view part =
        (slash == std::string_view::npos) ? rel_path.substr(pos) : rel_path.substr(pos, slash - pos);
    if (!part.empty()) {
      cur = FindChildCaseInsensitive(cur, part);
      if (cur.empty()) return {};
    }
    if (slash == std::string_view::npos) break;
    pos = slash + 1u;
  }
  return cur;
}

// Local source reader supporting both extracted folders and Xbox/360 XDVDFS .iso files.
struct ArtSource {
  bool is_iso = false;
  fs::path folder_root;
  doa4::xdvdfs::FileSource iso_source;
  std::optional<doa4::xdvdfs::Volume> iso_volume;

  struct Blob {
    bool is_iso = false;
    fs::path disk_path;
    uint64_t iso_offset = 0;
    uint64_t size = 0;
  };

  bool Open(const fs::path& path) {
    if (path.empty()) return false;
    std::error_code ec;
    if (fs::is_directory(path, ec) && !ec) {
      is_iso = false;
      folder_root = path;
      return true;
    }
    ec.clear();
    if (!fs::is_regular_file(path, ec) || ec) return false;
    if (!iso_source.Open(path)) return false;
    doa4::xdvdfs::Error err = doa4::xdvdfs::Error::kNone;
    auto vol = doa4::xdvdfs::ReadVolume(iso_source, &err);
    if (!vol) {
      return false;
    }
    is_iso = true;
    iso_volume = std::move(*vol);
    return true;
  }

  std::optional<Blob> FindFile(std::initializer_list<std::string_view> candidates,
                               bool check_parent_dir = false) const {
    if (is_iso) {
      if (!iso_volume) return std::nullopt;
      for (std::string_view rel : candidates) {
        if (const auto* entry = doa4::xdvdfs::FindFile(*iso_volume, rel)) {
          Blob b;
          b.is_iso = true;
          b.iso_offset = entry->offset;
          b.size = entry->size;
          return b;
        }
      }
      return std::nullopt;
    }

    auto try_root = [](const fs::path& root,
                       std::initializer_list<std::string_view> rels) -> std::optional<Blob> {
      if (root.empty()) return std::nullopt;
      for (std::string_view rel : rels) {
        const fs::path p = FindRelPathCaseInsensitive(root, rel);
        if (p.empty()) continue;
        std::error_code ec;
        if (!fs::is_regular_file(p, ec) || ec) continue;
        const uint64_t sz = fs::file_size(p, ec);
        if (ec) continue;
        Blob b;
        b.is_iso = false;
        b.disk_path = p;
        b.size = sz;
        return b;
      }
      return std::nullopt;
    };

    if (auto found = try_root(folder_root, candidates)) return found;
    if (check_parent_dir) {
      const fs::path parent = folder_root.parent_path();
      if (!parent.empty() && parent != folder_root) {
        return try_root(parent, candidates);
      }
    }
    return std::nullopt;
  }

  bool OpenBlobReader(const Blob& blob, std::ifstream& file_out, containers::ReadAtFn& read_at) {
    if (blob.is_iso) {
      read_at = [this, off0 = blob.iso_offset, sz = blob.size](uint64_t off, void* dst,
                                                                size_t n) -> bool {
        if (off > sz || n > sz - off) return false;
        return iso_source.Read(off0 + off, dst, n);
      };
      return true;
    }
    file_out.close();
    file_out.clear();
    file_out.open(blob.disk_path, std::ios::binary);
    if (!file_out.is_open()) return false;
    read_at = [&file_out, sz = blob.size](uint64_t off, void* dst, size_t n) -> bool {
      if (off > sz || n > sz - off) return false;
      file_out.clear();
      file_out.seekg(static_cast<std::streamoff>(off), std::ios::beg);
      if (!file_out) return false;
      file_out.read(static_cast<char*>(dst), static_cast<std::streamsize>(n));
      return file_out.gcount() == static_cast<std::streamsize>(n);
    };
    return true;
  }

  std::optional<std::vector<uint8_t>> ReadBlobAll(const Blob& blob, uint64_t max_bytes) {
    if (blob.size == 0u || blob.size > max_bytes) return std::nullopt;
    std::ifstream file;
    containers::ReadAtFn read_at;
    if (!OpenBlobReader(blob, file, read_at)) return std::nullopt;
    std::vector<uint8_t> buf(static_cast<size_t>(blob.size));
    if (!read_at(0u, buf.data(), buf.size())) return std::nullopt;
    return buf;
  }

  std::optional<std::vector<uint8_t>> ReadAfsEntryByName(const Blob& afs_blob,
                                                         std::string_view entry_name) {
    std::ifstream file;
    containers::ReadAtFn read_at;
    if (!OpenBlobReader(afs_blob, file, read_at)) return std::nullopt;
    std::vector<containers::AfsEntry> entries;
    if (!containers::ParseAfsTable(read_at, afs_blob.size, entries)) return std::nullopt;
    for (const auto& e : entries) {
      if (EqualsIgnoreCaseAscii(e.name, entry_name)) {
        if (e.size == 0u || e.size > kMaxAfsEntryBytes) return std::nullopt;
        if (uint64_t(e.offset) + uint64_t(e.size) > afs_blob.size) return std::nullopt;
        std::vector<uint8_t> out(e.size);
        if (!read_at(e.offset, out.data(), out.size())) return std::nullopt;
        return out;
      }
    }
    return std::nullopt;
  }

  std::optional<std::vector<uint8_t>> ReadAfsEntryBySlot(const Blob& afs_blob, uint32_t slot) {
    std::ifstream file;
    containers::ReadAtFn read_at;
    if (!OpenBlobReader(afs_blob, file, read_at)) return std::nullopt;
    std::vector<containers::AfsEntry> entries;
    if (!containers::ParseAfsTable(read_at, afs_blob.size, entries) || slot >= entries.size()) {
      return std::nullopt;
    }
    const auto& e = entries[slot];
    if (e.size == 0u || e.size > kMaxAfsEntryBytes) return std::nullopt;
    if (uint64_t(e.offset) + uint64_t(e.size) > afs_blob.size) return std::nullopt;
    std::vector<uint8_t> out(e.size);
    if (!read_at(e.offset, out.data(), out.size())) return std::nullopt;
    return out;
  }
};

// ---- Xbox 360 Xenos 2D Untiling & XPR2 Decoder --------------------------------------------------

size_t XenosTiled2DTexelIndex(uint32_t x, uint32_t y, uint32_t width_aligned,
                              uint32_t log2_bpp) noexcept {
  const uint32_t macro = ((x >> 5) + (y >> 5) * (width_aligned >> 5)) << (log2_bpp + 7u);
  const uint32_t micro = ((x & 7u) + ((y & 6u) << 2)) << log2_bpp;
  const uint32_t offset =
      macro + ((micro & ~15u) << 1) + (micro & 15u) + ((y & 8u) << (3u + log2_bpp));
  const uint32_t tiled_bytes = ((offset & ~511u) << 3) + ((offset & 448u) << 2) + (offset & 63u) +
                               ((y & 16u) << 7) + (((((y & 8u) >> 2) + (x >> 3)) & 3u) << 6);
  return static_cast<size_t>(tiled_bytes >> log2_bpp);
}

struct Xpr2Tx2d {
  bool tiled = false;
  uint32_t base_off = 0;
  uint32_t endian = 0;
  uint32_t fmt = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  std::array<uint8_t, 4> swizzle{};
};

std::optional<Xpr2Tx2d> ParseXpr2Tx2dAt(std::span<const uint8_t> blob, size_t idx,
                                        uint32_t res_cnt) {
  if (idx >= res_cnt) return std::nullopt;
  const size_t entry_off = 16u + idx * 16u;
  if (entry_off + 16u > blob.size()) return std::nullopt;
  if (std::memcmp(blob.data() + entry_off, "TX2D", 4) != 0) return std::nullopt;
  const uint32_t desc_off = ReadBe32(blob.data() + entry_off + 4u);
  const uint32_t desc_sz = ReadBe32(blob.data() + entry_off + 8u);
  if (desc_sz < 24u) return std::nullopt;
  const uint64_t desc_start = 12ull + uint64_t(desc_off);
  if (desc_start + uint64_t(desc_sz) > blob.size()) return std::nullopt;
  const uint8_t* fc_ptr = blob.data() + static_cast<size_t>(desc_start + desc_sz - 24u);
  const uint32_t fc0 = ReadBe32(fc_ptr + 0u);
  const uint32_t fc1 = ReadBe32(fc_ptr + 4u);
  const uint32_t fc2 = ReadBe32(fc_ptr + 8u);
  const uint32_t fc3 = ReadBe32(fc_ptr + 12u);

  Xpr2Tx2d tx;
  tx.tiled = ((fc0 >> 31) & 1u) != 0u;
  tx.base_off = fc1 & 0xFFFFF000u;
  tx.endian = (fc1 >> 6) & 3u;
  tx.fmt = fc1 & 0x3Fu;
  tx.width = (fc2 & 0x1FFFu) + 1u;
  tx.height = ((fc2 >> 13) & 0x1FFFu) + 1u;
  for (int k = 0; k < 4; ++k) {
    tx.swizzle[static_cast<size_t>(k)] = static_cast<uint8_t>((fc3 >> (1 + 3 * k)) & 7u);
  }
  if (tx.width == 0u || tx.height == 0u || tx.width > kMaxTexDim || tx.height > kMaxTexDim) {
    return std::nullopt;
  }
  return tx;
}

std::array<uint8_t, 4> DecodeXenosRgba8888Texel(const uint8_t* p, uint32_t endian,
                                               const std::array<uint8_t, 4>& sw) noexcept {
  uint32_t v = 0u;
  if (endian == 2u) {
    v = ReadBe32(p);
  } else if (endian == 1u) {
    v = (uint32_t(p[1]) << 0) | (uint32_t(p[0]) << 8) | (uint32_t(p[3]) << 16) |
        (uint32_t(p[2]) << 24);
  } else {
    v = ReadLe32(p);
  }
  const uint8_t comp[4] = {
      static_cast<uint8_t>(v & 0xFFu),
      static_cast<uint8_t>((v >> 8) & 0xFFu),
      static_cast<uint8_t>((v >> 16) & 0xFFu),
      static_cast<uint8_t>((v >> 24) & 0xFFu),
  };
  auto pick = [&](uint8_t s) -> uint8_t {
    if (s < 4u) return comp[s];
    if (s == 4u) return 0u;
    if (s == 5u) return 255u;
    return 255u;
  };
  return {pick(sw[0]), pick(sw[1]), pick(sw[2]), pick(sw[3])};
}

std::optional<RgbaImage> DecodeXpr2Rgba8888(std::span<const uint8_t> data_region,
                                            const Xpr2Tx2d& tx) {
  if (tx.base_off >= data_region.size()) return std::nullopt;
  const uint8_t* base = data_region.data() + tx.base_off;
  const size_t avail = data_region.size() - tx.base_off;
  const uint32_t w_aligned = tx.tiled ? ((tx.width + 31u) & ~31u) : tx.width;

  RgbaImage img;
  img.width = static_cast<int>(tx.width);
  img.height = static_cast<int>(tx.height);
  img.pixels.resize(static_cast<size_t>(tx.width) * static_cast<size_t>(tx.height) * 4u);

  for (uint32_t y = 0; y < tx.height; ++y) {
    for (uint32_t x = 0; x < tx.width; ++x) {
      const size_t tex_idx = tx.tiled ? XenosTiled2DTexelIndex(x, y, w_aligned, 2u)
                                      : (static_cast<size_t>(y) * tx.width + x);
      const size_t byte_off = tex_idx * 4u;
      if (byte_off + 4u > avail) return std::nullopt;
      const auto rgba = DecodeXenosRgba8888Texel(base + byte_off, tx.endian, tx.swizzle);
      const size_t dst = (static_cast<size_t>(y) * tx.width + x) * 4u;
      img.pixels[dst + 0] = rgba[0];
      img.pixels[dst + 1] = rgba[1];
      img.pixels[dst + 2] = rgba[2];
      img.pixels[dst + 3] = rgba[3];
    }
  }
  return img;
}

// ---- OG Xbox Morton Unswizzle & DXT1 Decoder ----------------------------------------------------

size_t OgXboxSwizzleIndex(uint32_t x, uint32_t y, uint32_t width, uint32_t height) noexcept {
  uint32_t idx = 0u;
  uint32_t bit = 1u;
  uint32_t mx = width;
  uint32_t my = height;
  while (mx > 1u || my > 1u) {
    if (mx > 1u) {
      if (x & 1u) idx |= bit;
      x >>= 1;
      bit <<= 1;
      mx >>= 1;
    }
    if (my > 1u) {
      if (y & 1u) idx |= bit;
      y >>= 1;
      bit <<= 1;
      my >>= 1;
    }
  }
  return static_cast<size_t>(idx);
}

std::optional<RgbaImage> DecodeDxt1(const uint8_t* src, size_t avail, uint32_t width,
                                    uint32_t height) {
  if ((width % 4u) != 0u || (height % 4u) != 0u) return std::nullopt;
  const uint32_t bw = width / 4u;
  const uint32_t bh = height / 4u;
  const size_t need = static_cast<size_t>(bw) * static_cast<size_t>(bh) * 8u;
  if (need > avail) return std::nullopt;

  RgbaImage img;
  img.width = static_cast<int>(width);
  img.height = static_cast<int>(height);
  img.pixels.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u, 255u);

  auto expand565 = [](uint16_t c) -> std::array<uint8_t, 4> {
    const uint8_t r = static_cast<uint8_t>(((c >> 11) & 31u) * 255u / 31u);
    const uint8_t g = static_cast<uint8_t>(((c >> 5) & 63u) * 255u / 63u);
    const uint8_t b = static_cast<uint8_t>((c & 31u) * 255u / 31u);
    return {r, g, b, 255u};
  };

  for (uint32_t by = 0; by < bh; ++by) {
    for (uint32_t bx = 0; bx < bw; ++bx) {
      const uint8_t* blk = src + (static_cast<size_t>(by) * bw + bx) * 8u;
      const uint16_t c0 = ReadLe16(blk);
      const uint16_t c1 = ReadLe16(blk + 2);
      const uint32_t bits = ReadLe32(blk + 4);
      std::array<std::array<uint8_t, 4>, 4> pal{};
      pal[0] = expand565(c0);
      pal[1] = expand565(c1);
      if (c0 > c1) {
        for (size_t k = 0; k < 3; ++k) {
          pal[2][k] = static_cast<uint8_t>((2u * pal[0][k] + pal[1][k] + 1u) / 3u);
          pal[3][k] = static_cast<uint8_t>((pal[0][k] + 2u * pal[1][k] + 1u) / 3u);
        }
        pal[2][3] = 255u;
        pal[3][3] = 255u;
      } else {
        for (size_t k = 0; k < 3; ++k) {
          pal[2][k] = static_cast<uint8_t>((pal[0][k] + pal[1][k]) / 2u);
        }
        pal[2][3] = 255u;
        pal[3] = {0u, 0u, 0u, 0u};
      }
      for (uint32_t py = 0; py < 4u; ++py) {
        for (uint32_t px = 0; px < 4u; ++px) {
          const uint32_t ci = (bits >> (2u * (py * 4u + px))) & 3u;
          const size_t dst =
              (static_cast<size_t>(by * 4u + py) * width + (bx * 4u + px)) * 4u;
          img.pixels[dst + 0] = pal[ci][0];
          img.pixels[dst + 1] = pal[ci][1];
          img.pixels[dst + 2] = pal[ci][2];
          img.pixels[dst + 3] = pal[ci][3];
        }
      }
    }
  }
  return img;
}

// ---- Image Processing & Compositing Helpers -----------------------------------------------------

struct Rect {
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
};

RgbaImage CropImage(const RgbaImage& src, Rect r) {
  r.x = std::clamp(r.x, 0, src.width);
  r.y = std::clamp(r.y, 0, src.height);
  r.w = std::clamp(r.w, 0, src.width - r.x);
  r.h = std::clamp(r.h, 0, src.height - r.y);
  RgbaImage out;
  out.width = r.w;
  out.height = r.h;
  out.pixels.resize(static_cast<size_t>(r.w) * static_cast<size_t>(r.h) * 4u);
  for (int y = 0; y < r.h; ++y) {
    const uint8_t* row = src.pixels.data() +
                         (static_cast<size_t>(r.y + y) * static_cast<size_t>(src.width) +
                          static_cast<size_t>(r.x)) *
                             4u;
    std::memcpy(out.pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(r.w) * 4u, row,
                static_cast<size_t>(r.w) * 4u);
  }
  return out;
}

std::optional<RgbaImage> TrimByAlpha(const RgbaImage& src, uint8_t min_alpha, int pad = 2) {
  int min_x = src.width, min_y = src.height, max_x = -1, max_y = -1;
  for (int y = 0; y < src.height; ++y) {
    for (int x = 0; x < src.width; ++x) {
      const uint8_t a = src.pixels[(static_cast<size_t>(y) * src.width + x) * 4u + 3u];
      if (a >= min_alpha) {
        min_x = std::min(min_x, x);
        min_y = std::min(min_y, y);
        max_x = std::max(max_x, x);
        max_y = std::max(max_y, y);
      }
    }
  }
  if (max_x < min_x || max_y < min_y) return std::nullopt;
  min_x = std::max(0, min_x - pad);
  min_y = std::max(0, min_y - pad);
  max_x = std::min(src.width - 1, max_x + pad);
  max_y = std::min(src.height - 1, max_y + pad);
  return CropImage(src, {min_x, min_y, max_x - min_x + 1, max_y - min_y + 1});
}

std::optional<RgbaImage> TrimByLuminance(const RgbaImage& src, uint8_t min_luma, int pad = 4) {
  int min_x = src.width, min_y = src.height, max_x = -1, max_y = -1;
  for (int y = 0; y < src.height; ++y) {
    for (int x = 0; x < src.width; ++x) {
      const uint8_t* p = src.pixels.data() + (static_cast<size_t>(y) * src.width + x) * 4u;
      const uint8_t m = std::max({p[0], p[1], p[2]});
      if (m >= min_luma) {
        min_x = std::min(min_x, x);
        min_y = std::min(min_y, y);
        max_x = std::max(max_x, x);
        max_y = std::max(max_y, y);
      }
    }
  }
  if (max_x < min_x || max_y < min_y) return std::nullopt;
  min_x = std::max(0, min_x - pad);
  min_y = std::max(0, min_y - pad);
  max_x = std::min(src.width - 1, max_x + pad);
  max_y = std::min(src.height - 1, max_y + pad);
  return CropImage(src, {min_x, min_y, max_x - min_x + 1, max_y - min_y + 1});
}

float CubicWeight(float t) noexcept {
  const float a = -0.5f;
  const float x = std::fabs(t);
  if (x <= 1.0f) return (a + 2.0f) * x * x * x - (a + 3.0f) * x * x + 1.0f;
  if (x < 2.0f) return a * x * x * x - 5.0f * a * x * x + 8.0f * a * x - 4.0f * a;
  return 0.0f;
}

uint8_t ClampByte(float v) noexcept {
  if (v <= 0.0f) return 0u;
  if (v >= 255.0f) return 255u;
  return static_cast<uint8_t>(v + 0.5f);
}

// High-quality resizer: box-averaged area filter when downscaling, Catmull-Rom bicubic when
// upscaling (keeps premultiplied alpha crisp on transparent logos).
RgbaImage ResizeImage(const RgbaImage& src, int dst_w, int dst_h) {
  RgbaImage dst;
  if (src.width <= 0 || src.height <= 0 || dst_w <= 0 || dst_h <= 0) return dst;
  dst.width = dst_w;
  dst.height = dst_h;
  dst.pixels.resize(static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h) * 4u, 0u);

  const bool downscaling = (dst_w < src.width || dst_h < src.height);
  const float scale_x = static_cast<float>(src.width) / static_cast<float>(dst_w);
  const float scale_y = static_cast<float>(src.height) / static_cast<float>(dst_h);

  if (downscaling) {
    for (int y = 0; y < dst_h; ++y) {
      const float sy0 = y * scale_y;
      const float sy1 = (y + 1) * scale_y;
      const int iy0 = std::max(0, static_cast<int>(std::floor(sy0)));
      const int iy1 = std::min(src.height - 1, static_cast<int>(std::floor(sy1)));
      for (int x = 0; x < dst_w; ++x) {
        const float sx0 = x * scale_x;
        const float sx1 = (x + 1) * scale_x;
        const int ix0 = std::max(0, static_cast<int>(std::floor(sx0)));
        const int ix1 = std::min(src.width - 1, static_cast<int>(std::floor(sx1)));

        double sum_r = 0.0, sum_g = 0.0, sum_b = 0.0, sum_a = 0.0, sum_w = 0.0;
        for (int sy = iy0; sy <= iy1; ++sy) {
          const float wy = std::min(sy1, static_cast<float>(sy + 1)) -
                           std::max(sy0, static_cast<float>(sy));
          if (wy <= 0.0f) continue;
          for (int sx = ix0; sx <= ix1; ++sx) {
            const float wx = std::min(sx1, static_cast<float>(sx + 1)) -
                             std::max(sx0, static_cast<float>(sx));
            if (wx <= 0.0f) continue;
            const double w = static_cast<double>(wx) * static_cast<double>(wy);
            const uint8_t* p = src.pixels.data() + (static_cast<size_t>(sy) * src.width + sx) * 4u;
            const double a = p[3] / 255.0;
            sum_r += p[0] * a * w;
            sum_g += p[1] * a * w;
            sum_b += p[2] * a * w;
            sum_a += p[3] * w;
            sum_w += w;
          }
        }
        uint8_t* out = dst.pixels.data() + (static_cast<size_t>(y) * dst_w + x) * 4u;
        if (sum_w > 0.0) {
          const double a_avg = sum_a / sum_w;
          if (a_avg > 0.5) {
            const double a_norm = a_avg / 255.0;
            out[0] = ClampByte(static_cast<float>((sum_r / sum_w) / a_norm));
            out[1] = ClampByte(static_cast<float>((sum_g / sum_w) / a_norm));
            out[2] = ClampByte(static_cast<float>((sum_b / sum_w) / a_norm));
            out[3] = ClampByte(static_cast<float>(a_avg));
          }
        }
      }
    }
    return dst;
  }

  // Catmull-Rom bicubic upscale (clamped premultiplied).
  for (int y = 0; y < dst_h; ++y) {
    const float gy = (y + 0.5f) * scale_y - 0.5f;
    const int iy = static_cast<int>(std::floor(gy));
    const float fy = gy - iy;
    float wy[4];
    for (int j = 0; j < 4; ++j) wy[j] = CubicWeight(fy - (j - 1));

    for (int x = 0; x < dst_w; ++x) {
      const float gx = (x + 0.5f) * scale_x - 0.5f;
      const int ix = static_cast<int>(std::floor(gx));
      const float fx = gx - ix;
      float wx[4];
      for (int i = 0; i < 4; ++i) wx[i] = CubicWeight(fx - (i - 1));

      float r = 0.0f, g = 0.0f, b = 0.0f, a = 0.0f;
      for (int j = 0; j < 4; ++j) {
        const int sy = std::clamp(iy + j - 1, 0, src.height - 1);
        for (int i = 0; i < 4; ++i) {
          const int sx = std::clamp(ix + i - 1, 0, src.width - 1);
          const float w = wx[i] * wy[j];
          const uint8_t* p = src.pixels.data() + (static_cast<size_t>(sy) * src.width + sx) * 4u;
          const float pa = p[3] / 255.0f;
          r += p[0] * pa * w;
          g += p[1] * pa * w;
          b += p[2] * pa * w;
          a += p[3] * w;
        }
      }
      uint8_t* out = dst.pixels.data() + (static_cast<size_t>(y) * dst_w + x) * 4u;
      const float ac = std::clamp(a, 0.0f, 255.0f);
      if (ac > 0.5f) {
        const float an = ac / 255.0f;
        out[0] = ClampByte(r / an);
        out[1] = ClampByte(g / an);
        out[2] = ClampByte(b / an);
        out[3] = ClampByte(ac);
      }
    }
  }
  return dst;
}

void ForceOpaque(RgbaImage& img) {
  for (size_t i = 3; i < img.pixels.size(); i += 4u) {
    img.pixels[i] = 255u;
  }
}

void ApplyBottomScrim(RgbaImage& card, float start_y_frac, float max_dark_alpha) {
  const int y0 = std::clamp(static_cast<int>(card.height * start_y_frac), 0, card.height);
  const float span = std::max(1.0f, static_cast<float>(card.height - y0));
  for (int y = y0; y < card.height; ++y) {
    const float t = static_cast<float>(y - y0) / span;
    const float a = std::clamp(t * t * max_dark_alpha, 0.0f, 0.92f);
    const float keep = 1.0f - a;
    for (int x = 0; x < card.width; ++x) {
      uint8_t* p = card.pixels.data() + (static_cast<size_t>(y) * card.width + x) * 4u;
      p[0] = ClampByte(p[0] * keep);
      p[1] = ClampByte(p[1] * keep);
      p[2] = ClampByte(p[2] * keep);
    }
  }
}

// Alpha-composites a transparent logo onto `card` with a crisp multi-offset drop shadow.
void CompositeLogoAlpha(RgbaImage& card, const RgbaImage& logo, int dst_x, int dst_y,
                        float shadow_strength = 0.78f) {
  static constexpr std::array<std::pair<int, int>, 9> kShadowOffsets = {{
      {-3, 3}, {0, 4}, {3, 3}, {-2, 2}, {2, 2}, {0, 2}, {-2, 0}, {2, 0}, {0, -1},
  }};
  for (const auto& [ox, oy] : kShadowOffsets) {
    const float pass_a = shadow_strength * 0.28f;
    for (int y = 0; y < logo.height; ++y) {
      const int cy = dst_y + y + oy;
      if (cy < 0 || cy >= card.height) continue;
      for (int x = 0; x < logo.width; ++x) {
        const int cx = dst_x + x + ox;
        if (cx < 0 || cx >= card.width) continue;
        const uint8_t sa = logo.pixels[(static_cast<size_t>(y) * logo.width + x) * 4u + 3u];
        if (sa == 0u) continue;
        const float a = (sa / 255.0f) * pass_a;
        const float keep = 1.0f - a;
        uint8_t* dst = card.pixels.data() + (static_cast<size_t>(cy) * card.width + cx) * 4u;
        dst[0] = ClampByte(dst[0] * keep);
        dst[1] = ClampByte(dst[1] * keep);
        dst[2] = ClampByte(dst[2] * keep);
      }
    }
  }

  for (int y = 0; y < logo.height; ++y) {
    const int cy = dst_y + y;
    if (cy < 0 || cy >= card.height) continue;
    for (int x = 0; x < logo.width; ++x) {
      const int cx = dst_x + x;
      if (cx < 0 || cx >= card.width) continue;
      const uint8_t* s = logo.pixels.data() + (static_cast<size_t>(y) * logo.width + x) * 4u;
      if (s[3] == 0u) continue;
      const float a = s[3] / 255.0f;
      const float inv = 1.0f - a;
      uint8_t* d = card.pixels.data() + (static_cast<size_t>(cy) * card.width + cx) * 4u;
      d[0] = ClampByte(s[0] * a + d[0] * inv);
      d[1] = ClampByte(s[1] * a + d[1] * inv);
      d[2] = ClampByte(s[2] * a + d[2] * inv);
      d[3] = 255u;
    }
  }
}

// Screen-blends a glowing-on-black logo (like DOA2U's emerald "ULTIMATE" plate) onto `card`.
void CompositeLogoScreenGlow(RgbaImage& card, const RgbaImage& glow, int dst_x, int dst_y) {
  for (int y = 0; y < glow.height; ++y) {
    const int cy = dst_y + y;
    if (cy < 0 || cy >= card.height) continue;
    for (int x = 0; x < glow.width; ++x) {
      const int cx = dst_x + x;
      if (cx < 0 || cx >= card.width) continue;
      const uint8_t* s = glow.pixels.data() + (static_cast<size_t>(y) * glow.width + x) * 4u;
      uint8_t* d = card.pixels.data() + (static_cast<size_t>(cy) * card.width + cx) * 4u;
      // Screen blend keeps bright neon halo transparent over black while boosting glow cleanly.
      for (int c = 0; c < 3; ++c) {
        const float sv = s[c] / 255.0f;
        const float dv = d[c] / 255.0f;
        const float out = 1.0f - (1.0f - dv) * (1.0f - sv);
        d[c] = ClampByte(out * 255.0f);
      }
      d[3] = 255u;
    }
  }
}

// Fits `logo` into (max_w, max_h) preserving aspect ratio and composites centered at (card_w/2, cy).
void PlaceAlphaLogoCentered(RgbaImage& card, const RgbaImage& raw_logo, int max_w, int max_h,
                            int center_y, uint8_t alpha_thresh = 16u) {
  const auto trimmed = TrimByAlpha(raw_logo, alpha_thresh, 2);
  if (!trimmed || trimmed->width <= 0 || trimmed->height <= 0) return;
  const float sx = static_cast<float>(max_w) / static_cast<float>(trimmed->width);
  const float sy = static_cast<float>(max_h) / static_cast<float>(trimmed->height);
  const float sc = std::min(sx, sy);
  const int rw = std::max(1, static_cast<int>(std::lround(trimmed->width * sc)));
  const int rh = std::max(1, static_cast<int>(std::lround(trimmed->height * sc)));
  const RgbaImage scaled = ResizeImage(*trimmed, rw, rh);
  const int dx = (card.width - rw) / 2;
  const int dy = center_y - rh / 2;
  CompositeLogoAlpha(card, scaled, dx, dy);
}

// ---- Per-Game Splash Composers ------------------------------------------------------------------

std::optional<RgbaImage> ComposeDoa4(ArtSource& src) {
  const auto spr = src.FindFile({"spr.afs"});
  if (!spr) return std::nullopt;

  // Prefer DOA4's crimson/gold phoenix artwork (spChrBG1.xpr) for strong carousel contrast against
  // DOA2U's electric-blue Ayane, DOA3's sunset Kasumi, and DOAX2's turquoise pool; fall back to
  // cobalt-blue spmovie.xpr if spChrBG1.xpr is absent.
  std::optional<RgbaImage> bg;
  for (std::string_view bg_name : {"spChrBG1.xpr", "spmovie.xpr"}) {
    if (const auto blob = src.ReadAfsEntryByName(*spr, bg_name)) {
      if (auto tex = DecodeXpr2Texture(*blob, 0u); tex && tex->width >= 720 && tex->height >= 720) {
        bg = std::move(*tex);
        break;
      }
    }
  }
  if (!bg) return std::nullopt;

  // The DOA4 phoenix motif occupies the upper-left 720x720 region of the 1024x1024 texture.
  RgbaImage card = ResizeImage(CropImage(*bg, {0, 0, 720, 720}), kCardSize, kCardSize);
  ForceOpaque(card);

  // Subtle warm lift & vignette polish so the dark phoenix feathers glow vividly on dark UI glass.
  for (int y = 0; y < card.height; ++y) {
    for (int x = 0; x < card.width; ++x) {
      const float dx = (x - card.width * 0.5f) / (card.width * 0.5f);
      const float dy = (y - card.height * 0.45f) / (card.height * 0.5f);
      const float glow = std::max(0.0f, 1.0f - (dx * dx + dy * dy) * 0.55f);
      uint8_t* p = card.pixels.data() + (static_cast<size_t>(y) * card.width + x) * 4u;
      p[0] = ClampByte(p[0] * 1.32f + 26.0f * glow);
      p[1] = ClampByte(p[1] * 1.24f + 8.0f * glow);
      p[2] = ClampByte(p[2] * 1.28f + 16.0f * glow);
    }
  }
  ApplyBottomScrim(card, 0.56f, 0.58f);

  if (const auto logo_blob = src.ReadAfsEntryByName(*spr, "spLogoW.xpr")) {
    if (const auto logo = DecodeXpr2Texture(*logo_blob, 0u)) {
      PlaceAlphaLogoCentered(card, *logo, 444, 110, 412, 16u);
    }
  }
  return card;
}

std::optional<RgbaImage> ComposeDoa2u(ArtSource& src) {
  std::optional<RgbaImage> card_opt;
  const auto datahdd = src.FindFile({"datahdd.afs", "DOA2/datahdd.afs"});

  // Primary backdrop: DOA2U hooded Ayane against electric-blue night clouds inside datahdd.afs
  // (spEnd.xpr TEX[0], active card x=114..398, y=2..192; crop 190x190 square centered on Ayane,
  // cleanly excluding the rounded card borders and lower-right Xbox badge).
  if (datahdd) {
    if (const auto end_blob = src.ReadAfsEntryByName(*datahdd, "spEnd.xpr")) {
      if (const auto tex = DecodeXpr0Texture(*end_blob, 0u);
          tex && tex->width >= 342 && tex->height >= 194) {
        RgbaImage sq = CropImage(*tex, {140, 4, 182, 182});
        card_opt = ResizeImage(sq, kCardSize, kCardSize);
        ForceOpaque(*card_opt);
      }
    }
  }

  // Fallback backdrop: official Kasumi portrait from default.xbe / DOA2.xbe $$XTIMAGE (128x128).
  if (!card_opt) {
    if (const auto xbe = src.FindFile({"default.xbe", "DOA2.xbe", "DOA2/DOA2.xbe"}, true)) {
      if (const auto bytes = src.ReadBlobAll(*xbe, kMaxXbeBytes)) {
        if (const auto icon = DecodeXbeXtImage(*bytes)) {
          card_opt = ResizeImage(*icon, kCardSize, kCardSize);
          ForceOpaque(*card_opt);
        }
      }
    }
  }
  if (!card_opt) return std::nullopt;

  RgbaImage& card = *card_opt;
  ApplyBottomScrim(card, 0.56f, 0.72f);

  // Official DOA2U title logo: spLogo.xpr TEX[0] ("DEAD OR ALIVE 2") + TEX[1] (emerald "ULTIMATE").
  if (datahdd) {
    if (const auto logo_blob = src.ReadAfsEntryByName(*datahdd, "spLogo.xpr")) {
      if (const auto doa2_logo = DecodeXpr0Texture(*logo_blob, 0u)) {
        PlaceAlphaLogoCentered(card, *doa2_logo, 444, 68, 396, 18u);
      }
      if (const auto ult_logo = DecodeXpr0Texture(*logo_blob, 1u)) {
        if (const auto trimmed = TrimByLuminance(*ult_logo, 36u, 6)) {
          const float sx = 360.0f / static_cast<float>(trimmed->width);
          const float sy = 68.0f / static_cast<float>(trimmed->height);
          const float sc = std::min(sx, sy);
          const int rw = std::max(1, static_cast<int>(std::lround(trimmed->width * sc)));
          const int rh = std::max(1, static_cast<int>(std::lround(trimmed->height * sc)));
          const RgbaImage scaled = ResizeImage(*trimmed, rw, rh);
          CompositeLogoScreenGlow(card, scaled, (card.width - rw) / 2, 452 - rh / 2);
        }
      }
    }
  }
  return card;
}

std::optional<RgbaImage> ComposeDoa3(ArtSource& src) {
  std::optional<RgbaImage> card_opt;
  const auto loadfile = src.FindFile({"loadfile.afs", "DOA3/loadfile.afs"});

  // Primary backdrop: DOA3 loadfile.afs slot 24 TEX[0] (1024x512 P8, active 720x480 high-res
  // sunset Kasumi key art; crop centered 480x480 square around Kasumi).
  if (loadfile) {
    if (const auto s24 = src.ReadAfsEntryBySlot(*loadfile, 24u)) {
      if (const auto tex = DecodeXpr0Texture(*s24, 0u);
          tex && tex->width == 1024 && tex->height == 512) {
        RgbaImage sq = CropImage(*tex, {110, 0, 480, 480});
        card_opt = ResizeImage(sq, kCardSize, kCardSize);
        ForceOpaque(*card_opt);
      }
    }
  }

  // Fallback backdrop: Default.xbe $$XTIMAGE (128x128 DXT1 sunset Kasumi).
  if (!card_opt) {
    if (const auto xbe = src.FindFile({"Default.xbe", "default.xbe", "DOA3/default.xbe"}, true)) {
      if (const auto bytes = src.ReadBlobAll(*xbe, kMaxXbeBytes)) {
        if (const auto icon = DecodeXbeXtImage(*bytes)) {
          card_opt = ResizeImage(*icon, kCardSize, kCardSize);
          ForceOpaque(*card_opt);
        }
      }
    }
  }
  if (!card_opt) return std::nullopt;

  RgbaImage& card = *card_opt;
  ApplyBottomScrim(card, 0.58f, 0.68f);

  // Official DOA3 metallic title logo: loadfile.afs slot 23 TEX[12] (512x64 P8).
  if (loadfile) {
    if (const auto s23 = src.ReadAfsEntryBySlot(*loadfile, 23u)) {
      if (const auto logo = DecodeXpr0Texture(*s23, 12u);
          logo && logo->width == 512 && logo->height == 64) {
        PlaceAlphaLogoCentered(card, *logo, 444, 72, 424, 16u);
      }
    }
  }
  return card;
}

std::optional<RgbaImage> ComposeDoax2(ArtSource& src) {
  const auto spr = src.FindFile({"spr.afs", "dat/spr.afs"});
  if (!spr) return std::nullopt;

  // Primary backdrop: DOAX2 spSublim.xpr TX2D[0] (1024x1024 P8; top 1024x720 is Zack Island
  // poolside Ayane — square crop x=296..1016, y=0..720 frames Ayane, pool, palms & umbrella).
  const auto sub_blob = src.ReadAfsEntryByName(*spr, "spSublim.xpr");
  if (!sub_blob) return std::nullopt;
  const auto bg = DecodeXpr2Texture(*sub_blob, 0u);
  if (!bg || bg->width < 1016 || bg->height < 720) return std::nullopt;

  RgbaImage card = ResizeImage(CropImage(*bg, {296, 0, 720, 720}), kCardSize, kCardSize);
  ForceOpaque(card);
  ApplyBottomScrim(card, 0.54f, 0.58f);

  // Official DOAX2 full-color logo with lime swoosh: spLogoW.xpr TX2D[0] (1024x512 RGBA8888).
  if (const auto logo_blob = src.ReadAfsEntryByName(*spr, "spLogoW.xpr")) {
    if (const auto logo = DecodeXpr2Texture(*logo_blob, 0u)) {
      PlaceAlphaLogoCentered(card, *logo, 444, 210, 392, 16u);
    }
  }
  return card;
}

}  // namespace

fs::path ArtFilePath(const fs::path& user_data, Game game) {
  if (user_data.empty()) return {};
  const std::string_view key = GameKey(game);
  if (key.empty() || key == "unknown") return {};
  return user_data / "jukebox" / "art" / doa4::PathFromUtf8(std::string(key) + ".png");
}

std::vector<uint8_t> EncodePngRgba(const RgbaImage& img) {
  if (img.width <= 0 || img.height <= 0 || img.width > static_cast<int>(kMaxTexDim) ||
      img.height > static_cast<int>(kMaxTexDim)) {
    return {};
  }
  const size_t stride = static_cast<size_t>(img.width) * 4u;
  if (img.pixels.size() != stride * static_cast<size_t>(img.height)) return {};

  // Build filtered scanlines using PNG filter type 1 (Sub) for crisp compression ratios.
  std::vector<uint8_t> raw((stride + 1u) * static_cast<size_t>(img.height));
  for (int y = 0; y < img.height; ++y) {
    const uint8_t* src_row = img.pixels.data() + static_cast<size_t>(y) * stride;
    uint8_t* dst_row = raw.data() + static_cast<size_t>(y) * (stride + 1u);
    dst_row[0] = 1u;  // Sub filter
    for (size_t i = 0; i < stride; ++i) {
      const uint8_t left = (i >= 4u) ? src_row[i - 4u] : 0u;
      dst_row[1u + i] = static_cast<uint8_t>(src_row[i] - left);
    }
  }

  mz_ulong comp_bound = mz_compressBound(static_cast<mz_ulong>(raw.size()));
  std::vector<uint8_t> comp(static_cast<size_t>(comp_bound));
  mz_ulong comp_len = comp_bound;
  if (mz_compress2(comp.data(), &comp_len, raw.data(), static_cast<mz_ulong>(raw.size()), 6) !=
      MZ_OK) {
    return {};
  }
  comp.resize(static_cast<size_t>(comp_len));

  std::vector<uint8_t> png;
  png.reserve(64u + comp.size());
  static constexpr uint8_t kSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  png.insert(png.end(), kSig, kSig + 8);

  std::vector<uint8_t> ihdr;
  ihdr.reserve(13u);
  AppendBe32(ihdr, static_cast<uint32_t>(img.width));
  AppendBe32(ihdr, static_cast<uint32_t>(img.height));
  ihdr.push_back(8u);  // bit depth
  ihdr.push_back(6u);  // color type: RGBA
  ihdr.push_back(0u);  // compression
  ihdr.push_back(0u);  // filter
  ihdr.push_back(0u);  // interlace
  AppendPngChunk(png, "IHDR", ihdr);
  AppendPngChunk(png, "IDAT", comp);
  AppendPngChunk(png, "IEND", {});
  return png;
}

std::optional<RgbaImage> DecodeXpr2Texture(std::span<const uint8_t> xpr2_blob, size_t tx2d_index) {
  if (xpr2_blob.size() < 16u || std::memcmp(xpr2_blob.data(), "XPR2", 4) != 0) {
    return std::nullopt;
  }
  const uint32_t hdr_sz = ReadBe32(xpr2_blob.data() + 4u);
  const uint32_t res_cnt = ReadBe32(xpr2_blob.data() + 12u);
  const uint64_t data_start = 12ull + uint64_t(hdr_sz);
  if (data_start >= xpr2_blob.size() || tx2d_index >= res_cnt) return std::nullopt;

  const auto tx = ParseXpr2Tx2dAt(xpr2_blob, tx2d_index, res_cnt);
  if (!tx) return std::nullopt;
  const std::span<const uint8_t> data_region = xpr2_blob.subspan(static_cast<size_t>(data_start));

  if (tx->fmt == 6u) {
    return DecodeXpr2Rgba8888(data_region, *tx);
  }
  if (tx->fmt == 2u) {
    // 8-bit indexed texture paired with the immediately following 256x1 RGBA8888 palette TX2D.
    const auto pal_tx = ParseXpr2Tx2dAt(xpr2_blob, tx2d_index + 1u, res_cnt);
    if (!pal_tx || pal_tx->fmt != 6u || pal_tx->width < 256u) return std::nullopt;
    const auto pal_img = DecodeXpr2Rgba8888(data_region, *pal_tx);
    if (!pal_img || pal_img->pixels.size() < 256u * 4u) return std::nullopt;

    if (tx->base_off >= data_region.size()) return std::nullopt;
    const uint8_t* base = data_region.data() + tx->base_off;
    const size_t avail = data_region.size() - tx->base_off;
    const uint32_t w_aligned = tx->tiled ? ((tx->width + 31u) & ~31u) : tx->width;

    RgbaImage img;
    img.width = static_cast<int>(tx->width);
    img.height = static_cast<int>(tx->height);
    img.pixels.resize(static_cast<size_t>(tx->width) * static_cast<size_t>(tx->height) * 4u);

    for (uint32_t y = 0; y < tx->height; ++y) {
      for (uint32_t x = 0; x < tx->width; ++x) {
        const size_t tex_idx = tx->tiled ? XenosTiled2DTexelIndex(x, y, w_aligned, 0u)
                                         : (static_cast<size_t>(y) * tx->width + x);
        if (tex_idx >= avail) return std::nullopt;
        const size_t pi = static_cast<size_t>(base[tex_idx]) * 4u;
        const size_t dst = (static_cast<size_t>(y) * tx->width + x) * 4u;
        img.pixels[dst + 0] = pal_img->pixels[pi + 0];
        img.pixels[dst + 1] = pal_img->pixels[pi + 1];
        img.pixels[dst + 2] = pal_img->pixels[pi + 2];
        img.pixels[dst + 3] = pal_img->pixels[pi + 3];
      }
    }
    return img;
  }
  return std::nullopt;
}

std::optional<RgbaImage> DecodeXpr0Texture(std::span<const uint8_t> xpr0_blob, size_t tex_index) {
  if (xpr0_blob.size() < 16u || std::memcmp(xpr0_blob.data(), "XPR0", 4) != 0) {
    return std::nullopt;
  }
  const uint32_t hdr_sz = ReadLe32(xpr0_blob.data() + 8u);
  if (hdr_sz < 16u || hdr_sz > xpr0_blob.size()) return std::nullopt;

  struct Xpr0Tex {
    uint32_t data_off = 0;
    uint32_t fmt = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    int palette_idx = -1;
  };
  std::vector<Xpr0Tex> texs;
  std::vector<uint32_t> pals;

  size_t pos = 12u;
  int next_p8_pal = 0;
  while (pos + 4u <= hdr_sz) {
    const uint32_t common = ReadLe32(xpr0_blob.data() + pos);
    if (common == 0xFFFFFFFFu) break;
    const uint32_t rtype = (common >> 16) & 7u;
    if (rtype == 4u) {
      if (pos + 20u > hdr_sz) return std::nullopt;
      Xpr0Tex t;
      t.data_off = ReadLe32(xpr0_blob.data() + pos + 4u);
      const uint32_t fmt_w = ReadLe32(xpr0_blob.data() + pos + 12u);
      const uint32_t sz_w = ReadLe32(xpr0_blob.data() + pos + 16u);
      t.fmt = (fmt_w >> 8) & 0xFFu;
      const uint32_t w_log = (fmt_w >> 20) & 0xFu;
      const uint32_t h_log = (fmt_w >> 24) & 0xFu;
      if (w_log != 0u || h_log != 0u) {
        if (w_log > 12u || h_log > 12u) return std::nullopt;
        t.width = 1u << w_log;
        t.height = 1u << h_log;
      } else {
        t.width = (sz_w & 0xFFFu) + 1u;
        t.height = ((sz_w >> 12) & 0xFFFu) + 1u;
      }
      if (t.fmt == 0x0Bu) {
        t.palette_idx = next_p8_pal++;
      }
      texs.push_back(t);
      pos += 20u;
    } else if (rtype == 3u) {
      if (pos + 12u > hdr_sz) return std::nullopt;
      pals.push_back(ReadLe32(xpr0_blob.data() + pos + 4u));
      pos += 12u;
    } else {
      break;
    }
  }

  if (tex_index >= texs.size()) return std::nullopt;
  const Xpr0Tex& t = texs[tex_index];
  if (t.width == 0u || t.height == 0u || t.width > kMaxTexDim || t.height > kMaxTexDim) {
    return std::nullopt;
  }
  const uint64_t base_off = uint64_t(hdr_sz) + uint64_t(t.data_off);
  if (base_off >= xpr0_blob.size()) return std::nullopt;
  const uint8_t* base = xpr0_blob.data() + static_cast<size_t>(base_off);
  const size_t avail = xpr0_blob.size() - static_cast<size_t>(base_off);

  if (t.fmt == 0x0Cu) {
    return DecodeDxt1(base, avail, t.width, t.height);
  }
  if (t.fmt == 0x0Bu) {
    if (t.palette_idx < 0 || static_cast<size_t>(t.palette_idx) >= pals.size()) {
      return std::nullopt;
    }
    const uint64_t pal_off = uint64_t(hdr_sz) + uint64_t(pals[static_cast<size_t>(t.palette_idx)]);
    if (pal_off + 1024ull > xpr0_blob.size()) return std::nullopt;
    const uint8_t* pal = xpr0_blob.data() + static_cast<size_t>(pal_off);
    const size_t px_count = static_cast<size_t>(t.width) * static_cast<size_t>(t.height);
    if (px_count > avail) return std::nullopt;

    RgbaImage img;
    img.width = static_cast<int>(t.width);
    img.height = static_cast<int>(t.height);
    img.pixels.resize(px_count * 4u);
    for (uint32_t y = 0; y < t.height; ++y) {
      for (uint32_t x = 0; x < t.width; ++x) {
        const size_t si = OgXboxSwizzleIndex(x, y, t.width, t.height);
        if (si >= avail) return std::nullopt;
        const uint8_t idx = base[si];
        const uint8_t* pe = pal + static_cast<size_t>(idx) * 4u;
        const size_t dst = (static_cast<size_t>(y) * t.width + x) * 4u;
        // OG Xbox P8 palettes are BGRA (B, G, R, A).
        img.pixels[dst + 0] = pe[2];
        img.pixels[dst + 1] = pe[1];
        img.pixels[dst + 2] = pe[0];
        img.pixels[dst + 3] = pe[3];
      }
    }
    return img;
  }
  if (t.fmt == 0x06u || t.fmt == 0x07u) {
    const size_t px_count = static_cast<size_t>(t.width) * static_cast<size_t>(t.height);
    if (px_count * 4u > avail) return std::nullopt;
    RgbaImage img;
    img.width = static_cast<int>(t.width);
    img.height = static_cast<int>(t.height);
    img.pixels.resize(px_count * 4u);
    for (uint32_t y = 0; y < t.height; ++y) {
      for (uint32_t x = 0; x < t.width; ++x) {
        const size_t si = OgXboxSwizzleIndex(x, y, t.width, t.height) * 4u;
        if (si + 4u > avail) return std::nullopt;
        const uint8_t* sp = base + si;
        const size_t dst = (static_cast<size_t>(y) * t.width + x) * 4u;
        img.pixels[dst + 0] = sp[2];
        img.pixels[dst + 1] = sp[1];
        img.pixels[dst + 2] = sp[0];
        img.pixels[dst + 3] = (t.fmt == 0x07u) ? 255u : sp[3];
      }
    }
    return img;
  }
  return std::nullopt;
}

std::optional<RgbaImage> DecodeXbeXtImage(std::span<const uint8_t> xbe_bytes) {
  if (xbe_bytes.size() < 0x128u || std::memcmp(xbe_bytes.data(), "XBEH", 4) != 0) {
    return std::nullopt;
  }
  const uint32_t base_addr = ReadLe32(xbe_bytes.data() + 0x104u);
  const uint32_t num_sections = ReadLe32(xbe_bytes.data() + 0x11Cu);
  const uint32_t sec_hdr_va = ReadLe32(xbe_bytes.data() + 0x120u);
  if (sec_hdr_va < base_addr || num_sections == 0u || num_sections > 256u) return std::nullopt;
  const uint64_t sec_hdr_off = uint64_t(sec_hdr_va - base_addr);
  if (sec_hdr_off + uint64_t(num_sections) * 56ull > xbe_bytes.size()) return std::nullopt;

  for (uint32_t i = 0; i < num_sections; ++i) {
    const size_t o = static_cast<size_t>(sec_hdr_off + uint64_t(i) * 56ull);
    const uint32_t raw_addr = ReadLe32(xbe_bytes.data() + o + 12u);
    const uint32_t raw_size = ReadLe32(xbe_bytes.data() + o + 16u);
    const uint32_t name_va = ReadLe32(xbe_bytes.data() + o + 20u);
    if (name_va < base_addr) continue;
    const uint64_t name_off = uint64_t(name_va - base_addr);
    if (name_off >= xbe_bytes.size()) continue;

    size_t name_len = 0u;
    while (name_off + name_len < xbe_bytes.size() && name_len < 64u &&
           xbe_bytes[static_cast<size_t>(name_off + name_len)] != 0u) {
      ++name_len;
    }
    const std::string_view sec_name(
        reinterpret_cast<const char*>(xbe_bytes.data() + static_cast<size_t>(name_off)), name_len);
    if (sec_name == "$$XTIMAGE") {
      if (raw_size == 0u || raw_size > kMaxXtImageBytes) return std::nullopt;
      if (uint64_t(raw_addr) + uint64_t(raw_size) > xbe_bytes.size()) return std::nullopt;
      return DecodeXpr0Texture(xbe_bytes.subspan(raw_addr, raw_size), 0u);
    }
  }
  return std::nullopt;
}

std::optional<RgbaImage> ExtractGameSplashArt(Game game, const fs::path& source) {
  ArtSource src;
  if (!src.Open(source)) return std::nullopt;
  switch (game) {
    case Game::kDoa4:
      return ComposeDoa4(src);
    case Game::kDoa2u:
      return ComposeDoa2u(src);
    case Game::kDoa3:
      return ComposeDoa3(src);
    case Game::kDoaX2:
      return ComposeDoax2(src);
    case Game::kCount:
      return std::nullopt;
  }
  return std::nullopt;
}

bool EnsureGameSplashArtCached(Game game, const fs::path& source, const fs::path& user_data,
                               bool force_overwrite) {
  const fs::path dst = ArtFilePath(user_data, game);
  if (dst.empty()) return false;
  std::error_code ec;
  if (!force_overwrite && fs::is_regular_file(dst, ec) && !ec && fs::file_size(dst, ec) > 64u &&
      !ec) {
    return true;
  }
  const auto img = ExtractGameSplashArt(game, source);
  if (!img) return false;
  const std::vector<uint8_t> png = EncodePngRgba(*img);
  if (png.empty()) return false;
  fs::create_directories(dst.parent_path(), ec);
  if (ec) return false;
  const std::string err = doa4::durable::WriteFile(
      dst, std::string_view(reinterpret_cast<const char*>(png.data()), png.size()));
  return err.empty();
}

}  // namespace doa4::jukebox_art
