"""Exercise the production padding guard and tile tracker without Metal."""
from pathlib import Path
import subprocess
import tempfile

sdk = Path(__file__).resolve().parents[2] / "out/sdk-source/rexglue-sdk"
cache = (sdk / "src/gpu/xenos/metal/metal_render_target_cache.mm").read_text()
header = (sdk / "include/rex/graphics/metal/metal_edram_authority.h").read_text()
tracker = header[header.index("class MetalEdramAuthorityTracker {"):]
tracker = tracker[:tracker.index("\n};") + 3]
guard = cache[cache.index("static bool ScenePaddingBacked("):cache.index(
    "bool MetalRenderTargetCache::PerformAttachmentColorResolveClear(")]
invalidate = cache.split("if (used_native_clear) {", 1)[1].split("++strip_native_clears_;", 1)[0]
code = """
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <vector>
namespace xenos { constexpr uint32_t kEDRAMTileCount = 2048; }
""" + tracker + guard + """
int main() {
  using T = MetalEdramAuthorityTracker;
  constexpr uint64_t attachment = 1;
  for (unsigned t=360;t<368;++t) {
    T tr;
    tr.MarkCanonical(360,t,1);
    tr.MarkCanonical(t+1,368,1);
    assert(!ScenePaddingBacked(tr,attachment));
    tr.MarkAttachment(attachment,t,t+1,2);
    assert(!ScenePaddingBacked(tr,attachment));
    tr.MarkAttachment(2,t,t+1,3);
    assert(ScenePaddingBacked(tr,attachment));
  }
  // All combinations of canonical copies and another texture's dirty tiles.
  for (unsigned mask=0;mask<256;++mask) {
    T canonical_authority_;
    auto& tr=canonical_authority_;
    uint64_t canonical_authority_order_=10;
    tr.MarkCanonical(360,369,1);
    tr.SynchronizeAttachment(attachment,360,369,2);
    for(unsigned i=0;i<8;++i)
      if(mask & (1u<<i)) tr.MarkAttachment(2,360+i,361+i,3);
    assert(ScenePaddingBacked(tr,attachment));
    tr.MarkAttachment(attachment,0,360,4);
""" + invalidate + """
    assert(tr.tile(368).clean_attachment==attachment);
    assert(tr.tile(359).authority_attachment==attachment);
    for(unsigned i=0;i<8;++i){
      auto& state=tr.tile(i+360);
      assert(state.clean_attachment!=attachment);
      assert(state.authority_attachment==((mask & (1u<<i)) ? 2 : 0));
    }
    unsigned restored=0;
    for(auto op:tr.SynchronizeAttachment(attachment,360,368,100)){
      if(op.kind==T::SyncKind::kMaterializeFromCanonical)
        restored+=op.end_tiles-op.start_tiles;
    }
    assert(restored==8);
  }
  // Compare batched updates with row-at-a-time updates, including neighbors.
  for(unsigned pitch : {8u,16u}) {
    T rows, batch;
    for(unsigned i=0;i<45;++i) rows.MarkCanonical(i*pitch,(i+1)*pitch,i+1);
    batch.MarkCanonical(0,45*pitch,1);
    for(unsigned i=0;i<2048;++i)
      assert(rows.tile(i).location==batch.tile(i).location);
  }
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "strip"
    subprocess.run(["clang++", "-std=c++17", "-O2", "-x", "c++", "-", "-o", exe],
                   input=code, text=True, check=True)
    subprocess.run([exe], check=True)
print("Strip padding ownership, restoration and batched span tests passed")
