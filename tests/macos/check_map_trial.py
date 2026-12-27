"""Run the renderer's effect-map timing decisions without a Metal device."""
from pathlib import Path
import subprocess
import tempfile

sdk = Path(__file__).resolve().parents[2] / "out/sdk-source/rexglue-sdk"
header = (sdk / "include/rex/graphics/metal/metal_command_processor.h").read_text()
code = "#include <cstdint>\n#include <cassert>\n"
code += header[header.index("  struct MapLeadTrial {"):header.index("} doa4_map_trial_;")]
code += """
};
int main() {
  MapLeadTrial t;
  auto frame = [&](double ms, unsigned draws=1700) {
    t.sampled = true;
    return t.Finish(draws,ms);
  };
  assert(!frame(18) && t.first);
  assert(!t.Finish(1700,19) && !t.first);
  for(unsigned n=0;n<100;n++) {
    frame(19); frame(18,1749);
    frame(19); frame(50);
    frame(19); frame(18,1200);
  }
  assert(t.pairs==0 && !t.first);
  auto compare = [&](double early, double batched, bool choice, bool confirm=false) {
    for(unsigned n=0;n<64;n++) {
      bool lead = (n%4 == 0 || n%4 == 3);
      assert(t.UseLead()==lead);
      assert(frame(lead ? early : batched, 1700+n%2*48)==(n==63));
    }
    assert(t.hold==(confirm ? 96u : 600u) && t.reversal==confirm && t.pairs==32);
    const unsigned hold=t.hold;
    for(unsigned i=0;i<hold;i++) {
      assert(t.UseLead()==choice);
      assert(!frame(18));
    }
    assert(!t.pairs && !t.hold && !t.first && !t.votes);
  };
  t = MapLeadTrial{false};
  compare(19,19,false); // No extra submission without evidence.
  compare(18,21,true);
  t = MapLeadTrial{};
  compare(19,19,true);
  compare(21,18,false);
  compare(18,18.1,false);
  compare(18,21,false,true);
  compare(19,19,false); // A tie clears the pending reversal.
  compare(18,21,false,true);
  compare(18,21,true);
  for(unsigned i=0;i<64;i++) frame(i==0 ? 29 : 18);
  assert(t.UseLead()); // A single stall cannot change the winner.
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "check_map_trial"
    subprocess.run(["clang++", "-std=c++17", "-x", "c++", "-", "-o", exe],
                   input=code, text=True, check=True)
    subprocess.run([exe], check=True)
print("Effect map comparisons, rejection, hysteresis and retesting passed")
