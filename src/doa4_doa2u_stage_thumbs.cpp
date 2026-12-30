// Real DOA2U Stage Select thumbnails composed from the player's own DOA2U copy into DOA4 Sheet 8.
// See doa4_doa2u_stage_thumbs.h.
#include "doa4_doa2u_stage_thumbs.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <numeric>
#include <optional>
#include <system_error>

#include "doa4_xdvdfs.h"

namespace doa4::doa2u_thumbs {

namespace {

constexpr uint32_t kMaxSpStgselBytes = 8u << 20;  // 8 MiB safety cap (real spStgsel.xpr is ~630 KiB)

uint32_t Be32(const uint8_t* p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

uint32_t Be32(std::span<const uint8_t> b, size_t off) { return Be32(b.data() + off); }

uint32_t Le32(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

void PutBe16(uint8_t* p, uint16_t v) {
  p[0] = uint8_t(v >> 8);
  p[1] = uint8_t(v & 0xFFu);
}

void PutBe32(uint8_t* p, uint32_t v) {
  p[0] = uint8_t(v >> 24);
  p[1] = uint8_t((v >> 16) & 0xFFu);
  p[2] = uint8_t((v >> 8) & 0xFFu);
  p[3] = uint8_t(v & 0xFFu);
}

uint16_t GuestReadBe16(const GuestBytes& guest, uint32_t addr) {
  return static_cast<uint16_t>((uint16_t(guest.Read(addr)) << 8) | uint16_t(guest.Read(addr + 1u)));
}

void GuestWriteBe16(const GuestBytes& guest, uint32_t addr, uint16_t v) {
  guest.Write(addr, static_cast<uint8_t>(v >> 8));
  guest.Write(addr + 1u, static_cast<uint8_t>(v & 0xFFu));
}

void GuestWriteBe32(const GuestBytes& guest, uint32_t addr, uint32_t v) {
  if (guest.write_be32) {
    guest.write_be32(addr, v);
    return;
  }
  guest.Write(addr, static_cast<uint8_t>(v >> 24));
  guest.Write(addr + 1u, static_cast<uint8_t>((v >> 16) & 0xFFu));
  guest.Write(addr + 2u, static_cast<uint8_t>((v >> 8) & 0xFFu));
  guest.Write(addr + 3u, static_cast<uint8_t>(v & 0xFFu));
}

std::string ToLowerAscii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    out.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
  }
  return out;
}

bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
    const char cb = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] - 'A' + 'a') : b[i];
    if (ca != cb) return false;
  }
  return true;
}

// Xenos 2D texture tiling offset (identical to doa4_title_word.cpp and DOA4's own Sheet 8 textures).
uint32_t TiledOffset(uint32_t x, uint32_t y, uint32_t width, uint32_t log_bpp) {
  const uint32_t aligned = (width + 31u) & ~31u;
  const uint32_t macro = ((x >> 5) + (y >> 5) * (aligned >> 5)) << (log_bpp + 7u);
  const uint32_t micro = ((x & 7u) + ((y & 6u) << 2)) << log_bpp;
  const uint32_t offset = macro + ((micro & ~15u) << 1) + (micro & 15u) +
                          ((y & 8u) << (3u + log_bpp)) + ((y & 1u) << 4);
  const uint32_t element = (((offset & ~511u) << 3) + ((offset & 448u) << 2) + (offset & 63u) +
                            ((y & 16u) << 7) + (((((y & 8u) >> 2) + (x >> 3)) & 3u) << 6)) >>
                           log_bpp;
  return element << log_bpp;
}

uint32_t Morton128(uint32_t x, uint32_t y) {
  uint32_t r = 0u;
  for (uint32_t bit = 0u; bit < 7u; ++bit) {
    r |= ((x >> bit) & 1u) << (2u * bit);
    r |= ((y >> bit) & 1u) << (2u * bit + 1u);
  }
  return r;
}

// Sub-range view into an opened xdvdfs::FileSource (for reading datahdd.afs directly inside an Xbox .iso).
class XisoSubSource final : public afs::Source {
 public:
  XisoSubSource(std::shared_ptr<xdvdfs::FileSource> iso, uint64_t base_offset, uint64_t byte_size)
      : iso_(std::move(iso)), base_(base_offset), size_(byte_size) {}
  uint64_t size() const override { return size_; }
  bool Read(uint64_t offset, void* dst, size_t n) const override {
    if (offset > size_ || n > size_ - offset) return false;
    return iso_->Read(base_ + offset, dst, n);
  }

 private:
  std::shared_ptr<xdvdfs::FileSource> iso_;
  uint64_t base_ = 0u;
  uint64_t size_ = 0u;
};

class OverlayAsSource final : public afs::Source {
 public:
  explicit OverlayAsSource(std::shared_ptr<const afs::Overlay> overlay) : overlay_(std::move(overlay)) {}
  uint64_t size() const override { return overlay_->size(); }
  bool Read(uint64_t offset, void* dst, size_t n) const override { return overlay_->Read(offset, dst, n); }

 private:
  std::shared_ptr<const afs::Overlay> overlay_;
};

std::string ReadNamedAfsEntry(const afs::Source& afs_src, std::string_view target_name, std::vector<uint8_t>* out) {
  std::string why;
  const std::optional<afs::Toc> toc = afs::ReadToc(afs_src, &why);
  if (!toc) return "datahdd.afs: " + why;
  if (toc->names_size < uint64_t(toc->count) * 48ull) {
    return "datahdd.afs: name table is too short";
  }
  std::vector<uint8_t> names(size_t(toc->count) * 48u);
  if (!afs_src.Read(toc->names_offset, names.data(), names.size())) {
    return "datahdd.afs: cannot read name table";
  }
  for (uint32_t i = 0u; i < toc->count; ++i) {
    const char* raw = reinterpret_cast<const char*>(names.data() + size_t(i) * 48u);
    size_t len = 0u;
    while (len < 32u && raw[len] != '\0') ++len;
    if (!EqualsIgnoreCaseAscii(std::string_view(raw, len), target_name)) continue;
    const uint32_t sz = toc->sizes[i];
    if (sz == 0u || sz > kMaxSpStgselBytes) {
      return "datahdd.afs: spStgsel.xpr has unexpected size " + std::to_string(sz);
    }
    out->resize(sz);
    if (!afs_src.Read(toc->offsets[i], out->data(), sz)) {
      out->clear();
      return "datahdd.afs: cannot read spStgsel.xpr";
    }
    return {};
  }
  return "datahdd.afs does not contain spStgsel.xpr";
}

// Catmull-Rom cubic weight (pure IEEE arithmetic, no libm transcendentals).
double CatmullRom(double x) {
  const double ax = x < 0.0 ? -x : x;
  if (ax >= 2.0) return 0.0;
  if (ax < 1.0) return (1.5 * ax - 2.5) * ax * ax + 1.0;
  return ((-0.5 * ax + 2.5) * ax - 4.0) * ax + 2.0;
}

uint8_t ClampByte(double v) {
  if (v <= 0.0) return 0u;
  if (v >= 255.0) return 255u;
  return static_cast<uint8_t>(std::floor(v + 0.5));
}

// Fallback rounded-corner alpha mask matching retail DOA4 160x96 stage cards (7px corner radius).
std::vector<uint8_t> FallbackRoundedMask() {
  std::vector<uint8_t> mask(size_t(kThumbWidth) * kThumbHeight, 255u);
  constexpr double kRadius = 6.5;
  for (uint32_t y = 0u; y < kThumbHeight; ++y) {
    for (uint32_t x = 0u; x < kThumbWidth; ++x) {
      const double cx = (x < 8u) ? kRadius : (x >= kThumbWidth - 8u ? (double(kThumbWidth) - 1.0 - kRadius) : double(x));
      const double cy = (y < 8u) ? kRadius : (y >= kThumbHeight - 8u ? (double(kThumbHeight) - 1.0 - kRadius) : double(y));
      const double dx = double(x) - cx;
      const double dy = double(y) - cy;
      const double dist = std::sqrt(dx * dx + dy * dy);
      if (dist > kRadius - 0.5) {
        const double cov = std::clamp((kRadius + 0.5) - dist, 0.0, 1.0);
        mask[size_t(y) * kThumbWidth + x] = ClampByte(cov * 255.0);
      }
    }
  }
  return mask;
}

// Reads DOA4's exact 160x96 rounded-corner alpha mask from img[3] (res[6] image + res[7] palette) in spStgN/spStgW.
std::optional<std::vector<uint8_t>> ExtractRetailThumbAlphaMask(std::span<const uint8_t> xpr, uint32_t hdr_sz,
                                                                uint32_t data_sz, uint32_t res_cnt) {
  if (res_cnt < 8u) return std::nullopt;
  const size_t data_base = size_t(12u) + hdr_sz;
  const auto load_res = [&](uint32_t idx, uint32_t* out_ro, uint32_t* out_rs) -> bool {
    const size_t e = 16u + size_t(idx) * 16u;
    if (e + 16u > data_base || std::memcmp(xpr.data() + e, "TX2D", 4) != 0) return false;
    *out_ro = Be32(xpr, e + 4u);
    *out_rs = Be32(xpr, e + 8u);
    return *out_rs == 40u && size_t(12u) + *out_ro + 40u <= data_base;
  };
  uint32_t img_ro = 0u, img_rs = 0u, pal_ro = 0u, pal_rs = 0u;
  if (!load_res(6u, &img_ro, &img_rs) || !load_res(7u, &pal_ro, &pal_rs)) return std::nullopt;

  const uint8_t* img_d = xpr.data() + 12u + img_ro;
  const uint8_t* pal_d = xpr.data() + 12u + pal_ro;
  const uint32_t img_dw1 = Be32(img_d + 20u);
  const uint32_t img_dw2 = Be32(img_d + 24u);
  const uint32_t pal_dw1 = Be32(pal_d + 20u);
  const uint32_t pal_dw2 = Be32(pal_d + 24u);
  const uint32_t img_w = (img_dw2 & 0x1FFFu) + 1u;
  const uint32_t img_h = ((img_dw2 >> 13) & 0x1FFFu) + 1u;
  const uint32_t pal_w = (pal_dw2 & 0x1FFFu) + 1u;
  if ((img_dw1 & 0x3Fu) != 0x02u || (pal_dw1 & 0x3Fu) != 0x06u) return std::nullopt;
  if (img_w < kThumbWidth || img_h < kThumbHeight || pal_w != 256u) return std::nullopt;

  const uint32_t img_off = img_dw1 & 0xFFFFF000u;
  const uint32_t pal_off = pal_dw1 & 0xFFFFF000u;
  const uint32_t aligned_w = (img_w + 31u) & ~31u;
  const uint32_t aligned_h = (img_h + 31u) & ~31u;
  if (uint64_t(img_off) + uint64_t(aligned_w) * aligned_h > data_sz) return std::nullopt;
  if (uint64_t(pal_off) + 0x8000u > data_sz) return std::nullopt;

  std::array<uint8_t, 256> pal_alpha{};
  for (uint32_t i = 0u; i < 256u; ++i) {
    pal_alpha[i] = xpr[data_base + pal_off + TiledOffset(i, 0u, 256u, 2u)];
  }
  std::vector<uint8_t> mask(size_t(kThumbWidth) * kThumbHeight);
  uint32_t opaque_center = 0u;
  for (uint32_t y = 0u; y < kThumbHeight; ++y) {
    for (uint32_t x = 0u; x < kThumbWidth; ++x) {
      const uint8_t idx = xpr[data_base + img_off + TiledOffset(x, y, img_w, 0u)];
      const uint8_t a = pal_alpha[idx];
      mask[size_t(y) * kThumbWidth + x] = a;
      if (x >= 16u && x < kThumbWidth - 16u && y >= 16u && y < kThumbHeight - 16u && a >= 250u) {
        ++opaque_center;
      }
    }
  }
  // Sanity-check that img[3] actually holds a filled stage card (otherwise use the fallback mask).
  if (opaque_center < 4000u) return std::nullopt;
  return mask;
}

struct ColorBox {
  size_t begin = 0u;
  size_t end = 0u;
  int r_min = 255, r_max = 0;
  int g_min = 255, g_max = 0;
  int b_min = 255, b_max = 0;
  int a_min = 255, a_max = 0;

  void Fit(const std::vector<Rgba>& pts) {
    r_min = g_min = b_min = a_min = 255;
    r_max = g_max = b_max = a_max = 0;
    for (size_t i = begin; i < end; ++i) {
      const Rgba& c = pts[i];
      r_min = std::min(r_min, int(c.r));
      r_max = std::max(r_max, int(c.r));
      g_min = std::min(g_min, int(c.g));
      g_max = std::max(g_max, int(c.g));
      b_min = std::min(b_min, int(c.b));
      b_max = std::max(b_max, int(c.b));
      a_min = std::min(a_min, int(c.a));
      a_max = std::max(a_max, int(c.a));
    }
  }

  int LongestSpan(int* out_axis) const {
    const int dr = r_max - r_min;
    const int dg = g_max - g_min;
    const int db = b_max - b_min;
    const int da = (a_max - a_min) * 2;  // prioritize separating corner AA alpha cleanly
    int best = dr;
    int axis = 0;
    if (dg > best) { best = dg; axis = 1; }
    if (db > best) { best = db; axis = 2; }
    if (da > best) { best = da; axis = 3; }
    if (out_axis) *out_axis = axis;
    return best;
  }
};

}  // namespace

const StageThumbSpec* LookupThumbSpecByName(std::string_view name) {
  const std::string lower = ToLowerAscii(name);
  for (const auto& spec : kThumbSpecs) {
    if (lower == spec.canonical_name) return &spec;
  }
  if (lower.find("frozen_peaks") != std::string::npos) return &kThumbSpecs[0];
  if (lower.find("zack") != std::string::npos || lower.find("_bc") != std::string::npos) return &kThumbSpecs[1];
  if (lower.find("aquarium") != std::string::npos || lower.find("_sea") != std::string::npos) return &kThumbSpecs[2];
  return nullptr;
}

std::string ReadSpStgselFromSource(const std::filesystem::path& doa2u_source, std::vector<uint8_t>* out) {
  if (!out) return "missing output buffer";
  out->clear();
  if (doa2u_source.empty()) return "no DOA2U source path configured";

  std::error_code ec;
  const std::filesystem::file_status st = std::filesystem::status(doa2u_source, ec);
  if (ec || !std::filesystem::exists(st)) {
    return "DOA2U source path does not exist";
  }

  if (std::filesystem::is_directory(st)) {
    const std::array<std::filesystem::path, 3> candidates = {
        doa2u_source / "datahdd.afs",
        doa2u_source / "DOA2" / "datahdd.afs",
        doa2u_source / "doa2" / "datahdd.afs",
    };
    for (const auto& cand : candidates) {
      if (auto src = afs::FileSource::Open(cand)) {
        return ReadNamedAfsEntry(*src, "spStgsel.xpr", out);
      }
    }
    return "datahdd.afs not found in DOA2U source folder";
  }

  if (std::filesystem::is_regular_file(st)) {
    auto iso = std::make_shared<xdvdfs::FileSource>();
    if (!iso->Open(doa2u_source)) return "cannot open DOA2U disc image";
    xdvdfs::Error err = xdvdfs::Error::kNone;
    const std::optional<xdvdfs::Volume> vol = xdvdfs::ReadVolume(*iso, &err);
    if (!vol) return "DOA2U source file is not a valid Xbox disc image";
    const xdvdfs::Entry* found = nullptr;
    for (const auto& ent : vol->entries) {
      if (ent.folder) continue;
      const size_t slash = ent.path.find_last_of('/');
      const std::string_view base = (slash == std::string::npos) ? std::string_view(ent.path)
                                                                 : std::string_view(ent.path).substr(slash + 1u);
      if (EqualsIgnoreCaseAscii(base, "datahdd.afs")) {
        found = &ent;
        break;
      }
    }
    if (!found) return "DOA2U disc image does not contain datahdd.afs";
    XisoSubSource afs_src(std::move(iso), found->offset, found->size);
    return ReadNamedAfsEntry(afs_src, "spStgsel.xpr", out);
  }

  return "DOA2U source is neither a folder nor a disc image";
}

std::string ExtractDoa2uThumb(std::span<const uint8_t> sp_stgsel, uint32_t pair_idx, bool bottom_half,
                              std::vector<Rgba>* out_90x64) {
  if (!out_90x64) return "missing output buffer";
  out_90x64->clear();
  if (sp_stgsel.size() < 12u || std::memcmp(sp_stgsel.data(), "XPR0", 4) != 0) {
    return "spStgsel.xpr is not an XPR0 archive";
  }
  const uint32_t total_sz = Le32(sp_stgsel.data() + 4u);
  const uint32_t hdr_sz = Le32(sp_stgsel.data() + 8u);
  if (hdr_sz < 12u || hdr_sz > sp_stgsel.size() || total_sz > sp_stgsel.size()) {
    return "spStgsel.xpr header sizes are out of bounds";
  }

  struct Pair {
    uint32_t tex_off = 0u;
    uint32_t pal_off = 0u;
    uint32_t fmt = 0u;
    uint32_t w = 0u;
    uint32_t h = 0u;
  };
  std::vector<Pair> pairs;
  size_t pos = 12u;
  while (pos + 4u <= hdr_sz) {
    const uint32_t c0 = Le32(sp_stgsel.data() + pos);
    if (c0 == 0xFFFFFFFFu) break;
    const uint32_t rtype0 = (c0 >> 16) & 7u;
    if (rtype0 != 4u || pos + 20u + 12u > hdr_sz) break;
    const uint32_t tex_off = Le32(sp_stgsel.data() + pos + 4u);
    const uint32_t tex_fmt = Le32(sp_stgsel.data() + pos + 12u);
    pos += 20u;
    const uint32_t c1 = Le32(sp_stgsel.data() + pos);
    const uint32_t rtype1 = (c1 >> 16) & 7u;
    if (rtype1 != 3u) break;
    const uint32_t pal_off = Le32(sp_stgsel.data() + pos + 4u);
    pos += 12u;
    const uint32_t dfmt = (tex_fmt >> 8) & 0xFFu;
    const uint32_t w = 1u << ((tex_fmt >> 20) & 0xFu);
    const uint32_t h = 1u << ((tex_fmt >> 24) & 0xFu);
    pairs.push_back(Pair{tex_off, pal_off, dfmt, w, h});
  }

  if (pair_idx >= pairs.size()) {
    return "spStgsel.xpr has only " + std::to_string(pairs.size()) + " texture pairs (need " +
           std::to_string(pair_idx) + ")";
  }
  const Pair& p = pairs[pair_idx];
  if (p.fmt != 0x0Bu || p.w != 128u || p.h != 128u) {
    return "spStgsel.xpr pair " + std::to_string(pair_idx) + " is not 128x128 P8";
  }
  if (uint64_t(hdr_sz) + p.tex_off + 16384ull > sp_stgsel.size() ||
      uint64_t(hdr_sz) + p.pal_off + 1024ull > sp_stgsel.size()) {
    return "spStgsel.xpr pair " + std::to_string(pair_idx) + " runs past end of file";
  }

  const uint8_t* tex = sp_stgsel.data() + hdr_sz + p.tex_off;
  const uint8_t* pal = sp_stgsel.data() + hdr_sz + p.pal_off;
  std::array<Rgba, 256> palette{};
  for (uint32_t i = 0u; i < 256u; ++i) {
    palette[i] = Rgba{pal[i * 4u + 2u], pal[i * 4u + 1u], pal[i * 4u + 0u], 255u};
  }

  out_90x64->resize(size_t(kDoa2uCropWidth) * kDoa2uCropHeight);
  const uint32_t y_base = bottom_half ? 64u : 0u;
  for (uint32_t y = 0u; y < kDoa2uCropHeight; ++y) {
    for (uint32_t x = 0u; x < kDoa2uCropWidth; ++x) {
      const uint8_t idx = tex[Morton128(x, y_base + y)];
      (*out_90x64)[size_t(y) * kDoa2uCropWidth + x] = palette[idx];
    }
  }
  return {};
}

std::vector<Rgba> ScaleThumb90x64To160x96(std::span<const Rgba> src_90x64) {
  std::vector<Rgba> out(size_t(kThumbWidth) * kThumbHeight);
  if (src_90x64.size() != size_t(kDoa2uCropWidth) * kDoa2uCropHeight) return out;

  const int sw = int(kDoa2uCropWidth);
  const int sh = int(kDoa2uCropHeight);
  for (uint32_t dy = 0u; dy < kThumbHeight; ++dy) {
    const double sy = (double(dy) + 0.5) * double(sh) / double(kThumbHeight) - 0.5;
    const int iy = int(std::floor(sy));
    double wy[4];
    for (int k = 0; k < 4; ++k) wy[k] = CatmullRom(sy - double(iy + k - 1));

    for (uint32_t dx = 0u; dx < kThumbWidth; ++dx) {
      const double sx = (double(dx) + 0.5) * double(sw) / double(kThumbWidth) - 0.5;
      const int ix = int(std::floor(sx));
      double wx[4];
      for (int k = 0; k < 4; ++k) wx[k] = CatmullRom(sx - double(ix + k - 1));

      double r = 0.0, g = 0.0, b = 0.0, wsum = 0.0;
      for (int ky = 0; ky < 4; ++ky) {
        const int py = std::clamp(iy + ky - 1, 0, sh - 1);
        for (int kx = 0; kx < 4; ++kx) {
          const int px = std::clamp(ix + kx - 1, 0, sw - 1);
          const double w = wx[kx] * wy[ky];
          const Rgba& c = src_90x64[size_t(py) * kDoa2uCropWidth + size_t(px)];
          r += double(c.r) * w;
          g += double(c.g) * w;
          b += double(c.b) * w;
          wsum += w;
        }
      }
      if (wsum > 1e-9) {
        r /= wsum;
        g /= wsum;
        b /= wsum;
      }
      out[size_t(dy) * kThumbWidth + dx] = Rgba{ClampByte(r), ClampByte(g), ClampByte(b), 255u};
    }
  }
  return out;
}

void QuantizeThumb(std::span<const Rgba> rgba_160x96, std::array<Rgba, 256>* out_palette,
                   std::vector<uint8_t>* out_indices) {
  out_palette->fill(Rgba{0u, 0u, 0u, 0u});
  out_indices->assign(rgba_160x96.size(), 0u);

  std::vector<Rgba> visible;
  visible.reserve(rgba_160x96.size());
  for (const Rgba& c : rgba_160x96) {
    if (c.a > 0u) visible.push_back(c);
  }
  if (visible.empty()) return;

  std::vector<ColorBox> boxes;
  boxes.reserve(255u);
  ColorBox root{0u, visible.size()};
  root.Fit(visible);
  boxes.push_back(root);

  while (boxes.size() < 255u) {
    size_t best_idx = boxes.size();
    int best_score = 0;
    int best_axis = 0;
    for (size_t i = 0u; i < boxes.size(); ++i) {
      if (boxes[i].end - boxes[i].begin < 2u) continue;
      int axis = 0;
      const int span = boxes[i].LongestSpan(&axis);
      if (span <= 0) continue;
      // Bias slightly toward larger boxes with wide color spread so dominant tones keep crisp gradients.
      const int score = span * int(std::min<size_t>(boxes[i].end - boxes[i].begin, 256u));
      if (score > best_score) {
        best_score = score;
        best_idx = i;
        best_axis = axis;
      }
    }
    if (best_idx == boxes.size()) break;

    ColorBox box = boxes[best_idx];
    const size_t mid = box.begin + (box.end - box.begin) / 2u;
    std::nth_element(visible.begin() + std::ptrdiff_t(box.begin), visible.begin() + std::ptrdiff_t(mid),
                     visible.begin() + std::ptrdiff_t(box.end), [best_axis](const Rgba& a, const Rgba& b) {
                       if (best_axis == 0) return a.r < b.r;
                       if (best_axis == 1) return a.g < b.g;
                       if (best_axis == 2) return a.b < b.b;
                       return a.a < b.a;
                     });
    ColorBox left{box.begin, mid};
    ColorBox right{mid, box.end};
    left.Fit(visible);
    right.Fit(visible);
    boxes[best_idx] = left;
    boxes.push_back(right);
  }

  const size_t pal_count = boxes.size();
  for (size_t bi = 0u; bi < pal_count; ++bi) {
    uint64_t sr = 0u, sg = 0u, sb = 0u, sa = 0u;
    const size_t n = boxes[bi].end - boxes[bi].begin;
    for (size_t i = boxes[bi].begin; i < boxes[bi].end; ++i) {
      sr += visible[i].r;
      sg += visible[i].g;
      sb += visible[i].b;
      sa += visible[i].a;
    }
    (*out_palette)[1u + bi] = Rgba{
        static_cast<uint8_t>((sr + n / 2u) / n),
        static_cast<uint8_t>((sg + n / 2u) / n),
        static_cast<uint8_t>((sb + n / 2u) / n),
        static_cast<uint8_t>((sa + n / 2u) / n),
    };
  }

  for (size_t pi = 0u; pi < rgba_160x96.size(); ++pi) {
    const Rgba& c = rgba_160x96[pi];
    if (c.a == 0u) {
      (*out_indices)[pi] = 0u;
      continue;
    }
    uint8_t best = 1u;
    int best_d = 0x7FFFFFFF;
    for (size_t bi = 1u; bi <= pal_count; ++bi) {
      const Rgba& p = (*out_palette)[bi];
      const int dr = int(c.r) - int(p.r);
      const int dg = int(c.g) - int(p.g);
      const int db = int(c.b) - int(p.b);
      const int da = (int(c.a) - int(p.a)) * 2;
      const int d = dr * dr + dg * dg + db * db + da * da;
      if (d < best_d) {
        best_d = d;
        best = static_cast<uint8_t>(bi);
        if (d == 0) break;
      }
    }
    (*out_indices)[pi] = best;
  }
}

std::string AppendThumbsToStageXpr(std::vector<uint8_t>* xpr, std::span<const std::vector<Rgba>> thumbs_160x96,
                                   uint32_t* out_first_img_idx) {
  if (!xpr || !out_first_img_idx) return "missing arguments";
  if (thumbs_160x96.empty()) return "no thumbnails to append";
  const std::vector<uint8_t>& src = *xpr;
  if (src.size() < 16u || std::memcmp(src.data(), "XPR2", 4) != 0) return "not an XPR2 file";

  const uint32_t old_hdr_sz = Be32(src, 4u);
  const uint32_t old_data_sz = Be32(src, 8u);
  const uint32_t old_res_cnt = Be32(src, 12u);
  if (uint64_t(12u) + old_hdr_sz + old_data_sz != src.size()) {
    return "XPR2 header and data sizes do not match file size";
  }
  if (old_res_cnt == 0u || (old_res_cnt & 1u) != 0u) {
    return "XPR2 resource count must be non-zero and even";
  }
  const size_t old_data_base = size_t(12u) + old_hdr_sz;
  if (16u + uint64_t(old_res_cnt) * 16u > old_data_base) {
    return "XPR2 resource table runs past header";
  }

  // Validate existing resource descriptors (must all be 40-byte TX2D descriptors).
  std::vector<std::array<uint8_t, 40>> existing_descs(old_res_cnt);
  for (uint32_t i = 0u; i < old_res_cnt; ++i) {
    const size_t ent = 16u + size_t(i) * 16u;
    if (std::memcmp(src.data() + ent, "TX2D", 4) != 0) {
      return "XPR2 resource " + std::to_string(i) + " is not TX2D";
    }
    const uint32_t ro = Be32(src, ent + 4u);
    const uint32_t rs = Be32(src, ent + 8u);
    if (rs != 40u || uint64_t(12u) + ro + 40u > old_data_base) {
      return "XPR2 TX2D descriptor " + std::to_string(i) + " has unexpected size or offset";
    }
    std::memcpy(existing_descs[i].data(), src.data() + 12u + ro, 40u);
  }

  for (size_t k = 0u; k < thumbs_160x96.size(); ++k) {
    if (thumbs_160x96[k].size() != size_t(kThumbWidth) * kThumbHeight) {
      return "thumbnail " + std::to_string(k) + " is not 160x96";
    }
  }

  const std::vector<uint8_t> alpha_mask =
      ExtractRetailThumbAlphaMask(src, old_hdr_sz, old_data_sz, old_res_cnt).value_or(FallbackRoundedMask());

  const uint32_t add_count = static_cast<uint32_t>(thumbs_160x96.size());
  const uint32_t new_res_cnt = old_res_cnt + add_count * 2u;
  const uint64_t new_data_sz_64 = uint64_t(old_data_sz) + uint64_t(add_count) * kAppendedPairBytes;
  const uint32_t table_bytes = 16u + new_res_cnt * 16u;
  const uint32_t empty_name_file_off = table_bytes;  // 4-byte zero slot holding ""
  const uint32_t desc_base_file_off = empty_name_file_off + 4u;
  const uint32_t need_hdr_end = desc_base_file_off + new_res_cnt * 40u;

  uint32_t new_hdr_end = static_cast<uint32_t>(old_data_base);
  if (need_hdr_end > new_hdr_end) {
    new_hdr_end = (need_hdr_end + 0xFFFu) & ~0xFFFu;
  }
  const uint32_t new_hdr_sz = new_hdr_end - 12u;
  if (uint64_t(new_hdr_end) + new_data_sz_64 > kSlotBuffer2Limit) {
    return "appended Sheet 8 XPR2 would exceed 8 MiB SlotBuffer[2] capacity";
  }

  std::vector<uint8_t> out(size_t(new_hdr_end) + size_t(new_data_sz_64), 0u);
  std::memcpy(out.data(), "XPR2", 4);
  PutBe32(out.data() + 4u, new_hdr_sz);
  PutBe32(out.data() + 8u, static_cast<uint32_t>(new_data_sz_64));
  PutBe32(out.data() + 12u, new_res_cnt);

  // Copy existing data section verbatim (all existing TX2D offsets remain unchanged!).
  std::memcpy(out.data() + new_hdr_end, src.data() + old_data_base, old_data_sz);

  const uint32_t name_rel_off = empty_name_file_off - 12u;
  const auto write_entry = [&](uint32_t idx, const uint8_t desc[40]) {
    const uint32_t desc_file_off = desc_base_file_off + idx * 40u;
    uint8_t* ent = out.data() + 16u + size_t(idx) * 16u;
    std::memcpy(ent, "TX2D", 4);
    PutBe32(ent + 4u, desc_file_off - 12u);
    PutBe32(ent + 8u, 40u);
    PutBe32(ent + 12u, name_rel_off);
    std::memcpy(out.data() + desc_file_off, desc, 40u);
  };

  for (uint32_t i = 0u; i < old_res_cnt; ++i) {
    write_entry(i, existing_descs[i].data());
  }

  // Write each appended 256x128 k_8 image + 256x1 8888 palette pair.
  for (uint32_t k = 0u; k < add_count; ++k) {
    std::vector<Rgba> masked = thumbs_160x96[k];
    for (size_t i = 0u; i < masked.size(); ++i) {
      masked[i].a = alpha_mask[i];
      if (masked[i].a == 0u) {
        masked[i].r = masked[i].g = masked[i].b = 0u;
      }
    }

    std::array<Rgba, 256> pal{};
    std::vector<uint8_t> indices;
    QuantizeThumb(masked, &pal, &indices);

    const uint32_t img_data_off = old_data_sz + k * kAppendedPairBytes;
    const uint32_t pal_data_off = img_data_off + 0x8000u;

    // Verified TX2D header layout from retail spStgN.xpr res[22] (256x128 k_8) and res[1] (256x1 8888 endian=2).
    uint8_t img_desc[40] = {};
    PutBe32(img_desc + 0u, 0x00030001u);
    PutBe32(img_desc + 4u, 0x00000000u);
    PutBe32(img_desc + 8u, 0xFFFF0000u);
    PutBe32(img_desc + 12u, 0xFFFF0000u);
    PutBe32(img_desc + 16u, 0x82000002u);
    PutBe32(img_desc + 20u, (img_data_off & 0xFFFFF000u) | 0x02u);
    PutBe32(img_desc + 24u, ((kAppendedTexHeight - 1u) << 13) | (kAppendedTexWidth - 1u));
    PutBe32(img_desc + 28u, 0x00001400u);
    PutBe32(img_desc + 32u, 0x00000000u);
    PutBe32(img_desc + 36u, 0x00000200u);

    uint8_t pal_desc[40] = {};
    PutBe32(pal_desc + 0u, 0x00030001u);
    PutBe32(pal_desc + 4u, 0x00000000u);
    PutBe32(pal_desc + 8u, 0xFFFF0000u);
    PutBe32(pal_desc + 12u, 0xFFFF0000u);
    PutBe32(pal_desc + 16u, 0x82000002u);
    PutBe32(pal_desc + 20u, (pal_data_off & 0xFFFFF000u) | 0x86u);
    PutBe32(pal_desc + 24u, 0x000000FFu);
    PutBe32(pal_desc + 28u, 0x00000C14u);
    PutBe32(pal_desc + 32u, 0x00000000u);
    PutBe32(pal_desc + 36u, 0x00000200u);

    write_entry(old_res_cnt + k * 2u, img_desc);
    write_entry(old_res_cnt + k * 2u + 1u, pal_desc);

    uint8_t* img_dst = out.data() + new_hdr_end + img_data_off;
    for (uint32_t y = 0u; y < kThumbHeight; ++y) {
      for (uint32_t x = 0u; x < kThumbWidth; ++x) {
        img_dst[TiledOffset(x, y, kAppendedTexWidth, 0u)] = indices[size_t(y) * kThumbWidth + x];
      }
    }

    uint8_t* pal_dst = out.data() + new_hdr_end + pal_data_off;
    for (uint32_t i = 0u; i < 256u; ++i) {
      const uint32_t at = TiledOffset(i, 0u, 256u, 2u);
      pal_dst[at + 0u] = pal[i].a;
      pal_dst[at + 1u] = pal[i].r;
      pal_dst[at + 2u] = pal[i].g;
      pal_dst[at + 3u] = pal[i].b;
    }
  }

  *out_first_img_idx = old_res_cnt / 2u;
  *xpr = std::move(out);
  return {};
}

ThumbBuildResult BuildStageThumbOverlay(const std::filesystem::path& game_root,
                                        const std::filesystem::path& doa2u_source,
                                        std::span<const std::string> listed_stage_names,
                                        std::shared_ptr<const afs::Overlay> over) {
  ThumbBuildResult res;
  std::vector<const StageThumbSpec*> specs;
  for (const std::string& name : listed_stage_names) {
    const StageThumbSpec* sp = LookupThumbSpecByName(name);
    if (!sp) continue;
    const bool dup = std::any_of(specs.begin(), specs.end(),
                                 [sp](const StageThumbSpec* cur) { return cur->virtual_base_id == sp->virtual_base_id; });
    if (!dup) specs.push_back(sp);
  }
  if (specs.empty()) {
    res.error = "no recognized DOA2U stages listed";
    return res;
  }

  std::vector<uint8_t> sp_stgsel;
  res.error = ReadSpStgselFromSource(doa2u_source, &sp_stgsel);
  if (!res.error.empty()) return res;

  std::vector<std::vector<Rgba>> thumbs_43;
  std::vector<std::vector<Rgba>> thumbs_169;
  thumbs_43.reserve(specs.size());
  thumbs_169.reserve(specs.size());
  for (const StageThumbSpec* sp : specs) {
    std::vector<Rgba> raw_43, raw_169;
    res.error = ExtractDoa2uThumb(sp_stgsel, sp->pair_43, sp->bottom_43, &raw_43);
    if (!res.error.empty()) return res;
    res.error = ExtractDoa2uThumb(sp_stgsel, sp->pair_169, sp->bottom_169, &raw_169);
    if (!res.error.empty()) return res;
    thumbs_43.push_back(ScaleThumb90x64To160x96(raw_43));
    thumbs_169.push_back(ScaleThumb90x64To160x96(raw_169));
    res.virtual_base_ids.push_back(sp->virtual_base_id);
  }

  std::shared_ptr<const afs::Source> original;
  if (over) {
    original = std::make_shared<OverlayAsSource>(std::move(over));
  } else {
    original = afs::FileSource::Open(game_root / kSprArchive);
  }
  if (!original) {
    res.error = "cannot open spr.afs";
    return res;
  }
  std::string why;
  const std::optional<afs::Toc> toc = afs::ReadToc(*original, &why);
  if (!toc) {
    res.error = "spr.afs: " + why;
    return res;
  }
  if (toc->count <= kSprStgW) {
    res.error = "spr.afs has only " + std::to_string(toc->count) + " entries";
    return res;
  }

  std::vector<uint8_t> stg_n(toc->sizes[kSprStgN]);
  std::vector<uint8_t> stg_w(toc->sizes[kSprStgW]);
  if (!original->Read(toc->offsets[kSprStgN], stg_n.data(), stg_n.size()) ||
      !original->Read(toc->offsets[kSprStgW], stg_w.data(), stg_w.size())) {
    res.error = "spr.afs: cannot read spStgN.xpr or spStgW.xpr";
    return res;
  }

  uint32_t first_n = 0u, first_w = 0u;
  res.error = AppendThumbsToStageXpr(&stg_n, thumbs_43, &first_n);
  if (!res.error.empty()) {
    res.error = "spStgN.xpr: " + res.error;
    return res;
  }
  res.error = AppendThumbsToStageXpr(&stg_w, thumbs_169, &first_w);
  if (!res.error.empty()) {
    res.error = "spStgW.xpr: " + res.error;
    return res;
  }
  if (first_n != kSheet8OrigEntryCount || first_w != kSheet8OrigEntryCount || stg_n.size() != stg_w.size()) {
    res.error = "spStgN.xpr and spStgW.xpr layouts do not match retail Sheet 8";
    return res;
  }

  const uint32_t new_size = static_cast<uint32_t>(stg_n.size());
  std::vector<afs::Replacement> replacements;
  replacements.push_back({kSprStgN, std::make_shared<afs::MemorySource>(std::move(stg_n))});
  replacements.push_back({kSprStgW, std::make_shared<afs::MemorySource>(std::move(stg_w))});
  res.overlay = afs::Overlay::Build(original, std::move(replacements), &why);
  if (!res.overlay) {
    res.error = "spr.afs: " + why;
    return res;
  }
  res.new_xpr_size = new_size;
  return res;
}

std::string InstallSheet8Extension(const GuestBytes& guest, const AllocFn& alloc,
                                   std::span<const uint8_t> virtual_base_ids, uint32_t new_xpr_size,
                                   std::vector<std::pair<uint8_t, uint32_t>>* out_sprites) {
  if (!alloc || !out_sprites) return "missing allocator or output";
  out_sprites->clear();
  if (virtual_base_ids.empty()) return "no stage thumbnails to register";
  if (new_xpr_size < kSheet8OrigSlotSize || new_xpr_size > kSlotBuffer2Limit) {
    return "new Sheet 8 size out of SlotBuffer[2] bounds";
  }

  const uint32_t orig_rects = guest.ReadBe32(kSheet8RectsPtrAddr);
  const uint32_t orig_planes = guest.ReadBe32(kSheet8PlanesPtrAddr);
  const uint16_t orig_entries = GuestReadBe16(guest, kSheet8EntryCountAddr);
  const uint32_t orig_slot_sz = guest.ReadBe32(kSheet8SlotSizeAddr);
  if (orig_rects != kSheet8OrigRectsAddr || orig_planes != kSheet8OrigPlanesAddr ||
      orig_entries != kSheet8OrigEntryCount || orig_slot_sz != kSheet8OrigSlotSize) {
    return "Sheet 8 guest tables do not match retail layout";
  }

  const uint32_t add_count = static_cast<uint32_t>(virtual_base_ids.size());
  const uint32_t new_rect_count = kSheet8OrigRectCount + add_count;
  const uint32_t new_entry_count = kSheet8OrigEntryCount + add_count;
  const uint32_t new_rects_addr = alloc(new_rect_count * 12u);
  const uint32_t new_planes_addr = alloc(new_entry_count * 8u);
  if (new_rects_addr == 0u || new_planes_addr == 0u) {
    return "guest heap allocation for extended Sheet 8 failed";
  }

  // Copy all 45 original Sheet 8 UiSpriteRect records verbatim.
  for (uint32_t i = 0u; i < kSheet8OrigRectCount * 12u; ++i) {
    guest.Write(new_rects_addr + i, guest.Read(orig_rects + i));
  }
  // Append new 160x96 UiSpriteRect records (sheet=8, img=15+k) -> sprite IDs 0x0008002D + k.
  for (uint32_t k = 0u; k < add_count; ++k) {
    uint8_t rec[12] = {};
    PutBe16(rec + 0u, 0u);
    PutBe16(rec + 2u, 0u);
    PutBe16(rec + 4u, static_cast<uint16_t>(kThumbWidth));
    PutBe16(rec + 6u, static_cast<uint16_t>(kThumbHeight));
    PutBe16(rec + 8u, static_cast<uint16_t>(kSheet8Index));
    PutBe16(rec + 10u, static_cast<uint16_t>(kSheet8OrigEntryCount + k));
    const uint32_t dst = new_rects_addr + (kSheet8OrigRectCount + k) * 12u;
    for (uint32_t j = 0u; j < 12u; ++j) guest.Write(dst + j, rec[j]);
    const uint32_t sprite_id = (kSheet8Index << 16) | (kSheet8OrigRectCount + k);
    out_sprites->push_back({virtual_base_ids[k], sprite_id});
  }

  // Zero-initialize the extended GfxTexturePlanes array.
  for (uint32_t i = 0u; i < new_entry_count * 8u; ++i) {
    guest.Write(new_planes_addr + i, 0u);
  }

  // Commit the 4 Sheet 8 pointers/sizes once both allocations are fully populated.
  GuestWriteBe32(guest, kSheet8RectsPtrAddr, new_rects_addr);
  GuestWriteBe32(guest, kSheet8PlanesPtrAddr, new_planes_addr);
  GuestWriteBe16(guest, kSheet8EntryCountAddr, static_cast<uint16_t>(new_entry_count));
  GuestWriteBe32(guest, kSheet8SlotSizeAddr, new_xpr_size);
  return {};
}

}  // namespace doa4::doa2u_thumbs
