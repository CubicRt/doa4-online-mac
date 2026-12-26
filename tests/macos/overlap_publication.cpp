#include "rex/graphics/metal/metal_memory_authority.h"
#include <cassert>
#include <cstdio>
#include <random>

using namespace rex::graphics::metal;
int main() {
  ConsumerDecision d;
  d.consumer = ConsumerKind::kHostCpuRead;
  auto add = [&](uint32_t address, uint32_t length, uint64_t tag) {
    d.selected.push_back({*GuestRange::FromExactBaseLength(address, length),
                          TransitState::kGpuCurrentShared, tag, d.selected.size()+1});
  };
  add(0, 65536, 1);
  add(65536, 64, 2);
  add(131072, 64, 3);
  assert(CompletedResolvePrefix(d, 0) == 0);
  assert(CompletedResolvePrefix(d, 1) == 1);
  assert(CompletedResolvePrefix(d, 2) == 2);
  assert(CompletedResolvePrefix(d, 3) == 0);
  d.consumer = ConsumerKind::kTexture;
  assert(!CompletedResolvePrefix(d, 2));
  d.consumer = ConsumerKind::kHostCpuRead;
  d.selected[2].submission = 0;
  assert(!CompletedResolvePrefix(d, 2));
  d.selected[2].submission = 3;
  d.selected[2].state = TransitState::kPendingMemexport;
  assert(!CompletedResolvePrefix(d, 2));
  d.selected[2].state = TransitState::kGpuCurrentShared;
  add(66000, 1, 4); // Disjoint bytes but same tracking page as second.
  assert(CompletedResolvePrefix(d, 2) == 1);
  add(65535, 2, 4); // Overlap both older writers.
  assert(!CompletedResolvePrefix(d, 2));
  d.selected.clear();
  add(0,1,1);
  add(65536,1,2);
  d.selected.back().sequence = 1;
  assert(!CompletedResolvePrefix(d, 1));
  std::mt19937 g(8);
  for (int n=0; n<10000; ++n) {
    d.selected.clear();
    unsigned count = 2 + g()%20;
    unsigned done = 1 + g()%(count-1);
    bool occupied[128] = {};
    for (unsigned i=0; i<count; ++i) {
      unsigned start = g()%(120*65536);
      unsigned size = 1+g()%131072;
      add(start,size,i+1);
      if (i>=done)
        for (unsigned j=start/65536; j<=(start+size-1)/65536; ++j) occupied[j]=true;
    }
    unsigned expected = done;
    for (unsigned i=0; i<expected; ++i) {
      auto r=d.selected[i].range;
      for (unsigned j=r.start()/65536; j<=(r.end()-1)/65536; ++j)
        if (occupied[j]) expected=i;
    }
    assert(CompletedResolvePrefix(d, done)==expected);
  }
  puts("Publication overlap boundary and 10,000 randomized cases passed");
}
