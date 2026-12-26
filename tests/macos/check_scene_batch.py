"""Exercise the Metal submission predicates and a two-strip fight frame."""
from pathlib import Path
import subprocess
import tempfile

sdk = Path(__file__).resolve().parents[2] / "out/sdk-source/rexglue-sdk"
src = (sdk / "src/gpu/xenos/metal/metal_command_processor.mm").read_text()
start = src.index("bool Doa4EffectMap(")
end = src.index("}  // namespace", start)
code = "#include <cstdint>\n#include <cassert>\n" + src[start:end] + """
int main() {
  for (unsigned mask=0; mask<64; ++mask)
    for (unsigned prior : {895u,896u,1500u})
      for (unsigned n : {0u,15u,16u,32u,64u,65u})
        assert(Doa4LeadMaps(mask&1,mask&2,mask&4,mask&8,mask&16,mask&32,prior,n)
               == (mask==13 && prior>=896 && n>=16 && n<=64));
  for (unsigned mask=0; mask<32; ++mask) {
    for (unsigned n : {0u,1u,64u,65u,128u}) {
      bool effect = Doa4EffectMap(mask&1,mask&2,256,256,256,mask&8,mask&16);
      bool defer = Doa4BatchMap(effect,mask&4,n);
      assert(defer == (mask==25 && n>0 && n<=64));
    }
  }
  for (unsigned dim=0;dim<3;dim++) {
    unsigned whp[]={256,256,256};
    whp[dim]=320;
    assert(!Doa4EffectMap(true,false,whp[0],whp[1],whp[2],true,true));
  }
  assert(!Doa4StartScene(true,192,640,true));
  assert(!Doa4StartScene(true,192,1280,false));
  assert(!Doa4StartScene(false,192,640,false));
  assert(!Doa4StartScene(true,191,640,false));
  // Four short effects followed by one larger map. Keep the fifth
  // submission and allow the next strip to overlap without a second flush.
  unsigned batch = 0;
  for (unsigned n : {10u,10u,10u,10u,85u}) {
    batch += n;
    assert(Doa4BatchMap(true,false,batch) == (batch < 125));
  }
  for (unsigned flags=0;flags<32;flags++) {
    assert(Doa4SceneAfterMap(flags&1,flags&2,(flags&4)?640:256,flags&8,flags&16)
           == (flags==5));
  }
  assert(Doa4SubmitFirstStrip(1250,192,640,false,true));
  assert(!Doa4SubmitFirstStrip(1250,192,640,false,false));
  bool pending=false,started=false;
  unsigned draws=0, early=0;
  for(int i=0;i<3;i++) {
    draws+=11;
    pending=Doa4BatchMap(Doa4EffectMap(true,started,256,256,256,true,true),false,draws);
    assert(pending);
  }
  for(int half=0;half<2;half++) {
    for(int i=0;i<890;i++) {
      if(Doa4StartScene(pending,draws,640,false)) {
        assert(half==0 && i==159);
        pending=false;
        started=true;
        draws=0;
        ++early;
      }
      ++draws;
    }
    draws=0;
  }
  assert(early==1);
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "scene_batch"
    subprocess.run(["clang++", "-std=c++17", "-include", "initializer_list",
                    "-x", "c++", "-", "-o", exe], input=code, text=True, check=True)
    subprocess.run([exe], check=True)
print("Map batching and early scene submission checks passed")
