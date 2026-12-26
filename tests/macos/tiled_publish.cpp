#include <rex/xenos/fetch.h>
#include "rex/graphics/metal/metal_scaled_cover_predicate.h"
// Compare bulk publication against the SDK's per-texel Xenos address mapping.
#include <rex/graphics/metal/metal_upstream_compat.h>
#include <rex/graphics/metal/metal_tiled_publish_run.h>
#include <rex/graphics/texture_address.h>
#include <cstdio>
#include <cstdlib>
#include <vector>

using rex::graphics::metal::PublishTiled32;
using rex::graphics::texture_address::Tiled2D;

static unsigned Check(unsigned x, unsigned y, unsigned w, unsigned h, unsigned pitch) {
  const unsigned size = pitch * ((y + h + 31) & ~31u) * 4;
  std::vector<unsigned char> expected(size), actual(size);
  for (unsigned j = y; j < y + h; ++j) {
    for (unsigned i = x; i < x + w; ++i) {
      unsigned off = Tiled2D(i, j, pitch, 2);
      for (unsigned k = 0; k < 4; ++k) ++expected.at(off + k);
    }
  }
  unsigned calls = 0;
  if (!PublishTiled32(x, y, w, h, pitch, size, [&](unsigned off, unsigned len) {
        ++calls;
        for (unsigned i = 0; i < len; ++i) ++actual.at(off + i);
      }) || actual != expected) std::abort();
  std::printf("%ux%u at %u,%u passed, %u copies\n", w, h, x, y, calls);
  return calls;
}

int main() {
  using rex::graphics::metal::SceneStripCoverage;
  constexpr auto left = SceneStripCoverage(1280, 0, false, true);
  static_assert(left == 640);
  static_assert(SceneStripCoverage(left, 640, true, true) == 1280);
  static_assert(SceneStripCoverage(0, 640, true, true) == 0);
  static_assert(SceneStripCoverage(left, 640, false, true) == 0);
  static_assert(SceneStripCoverage(left, 640, true, false) == 0);
  static_assert(SceneStripCoverage(1280, 0, true, true) == 640);
  static_assert(SceneStripCoverage(left, 320, true, true) == 0);
  if (Check(0, 0, 1280, 720, 1280) != 41 ||
      Check(0, 0, 320, 184, 320) != 11 ||
      Check(0, 0, 256, 256, 256) != 1) return 1;
  for (unsigned y = 0; y < 32; y += 8) {
    for (unsigned h = 8; h <= 72; h += 8) {
      Check(32, y, 64, h, 128);
      Check(0, y, 96, h, 96);
    }
  }
  Check(0, 0, 640, 720, 1280);
  Check(640, 0, 640, 720, 1280);
  Check(0, 0, 512, 512, 544);
  Check(32, 16, 96, 64, 192);
  Check(32, 48, 32, 16, 96);
  auto fail = [](unsigned, unsigned) { std::abort(); };
  if (PublishTiled32(0, 0, 32, 16, 32, 2047, fail) ||
      PublishTiled32(1, 0, 32, 16, 64, 8192, fail) ||
      PublishTiled32(0, 0, 320, 184, 320, 244735, fail) ||
      PublishTiled32(0, 0, 320, 183, 320, 245760, fail) ||
      PublishTiled32(32, 0, 32, 32, 32, 8192, fail)) return 1;
}
