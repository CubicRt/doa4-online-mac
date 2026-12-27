#!/usr/bin/env python3
"""Exact two-binding hot scene VS bool specialization proof and fallback."""
from pathlib import Path
import subprocess
import tempfile
root=Path(__file__).resolve().parents[2]
sdk=root/'out/sdk-source/rexglue-sdk'
cp=(sdk/'src/gpu/xenos/metal/metal_command_processor.mm').read_text()
cache=(sdk/'src/gpu/xenos/metal/metal_pipeline_cache.mm').read_text()
tx=(sdk/'src/gpu/xenos/pipeline/shader/dxbc_translator.h').read_text()
assert cp.index('marshal_block(XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031') < cp.index('if (vertex_bool_census && pixel_shader') < cp.index('// --- Bind. ---')
assert 'regs[XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031] & mask' in cp
assert '!std::getenv("XE_METAL_FORCE_BOOL")' in cp
assert 'vertex_shader->GetTextureBindings().empty()' in cp
assert 'if (++n>=128u)' in cp and 'std::array<uint64_t,4> admitted' in cp
route=cp[cp.index('if (vertex_bool_census && pixel_shader'):cp.index('// --- Bind. ---')]
assert 'specialized->is_metal_translated()' in route and 'specialized->IsValid() && specialized->has_metal_function()' in route
assert 'pipeline_cache_->TranslateShader(*specialized)' in route and 'if (ready) {' in route and 'pipeline=state;' in route
assert 'vertex_shader->GetTranslation(mod.value)' in route and 'vertex_shader->GetOrCreateTranslation(mod.value)' in route
assert 'key_bytes.modification = translation.GetModification();' in cache
assert 'identity.modification = translation->GetModification();' in cache
assert 'StripDoa4VertexBoolOrderKey(vertex_mod.vertex.metal_vertex_byte_orders)' in cache
assert 'DecodeDoa4VertexBoolOrderKey(mod.vertex.metal_vertex_byte_orders,mask,value)' in cache
assert 'translator.MetalStaticBoolConditionCount()' in cache
assert 'const u32 base = IsPixelShader() ? 128u : 0u;' in tx

code=r'''

#include <cassert>
#include <array>
#include <cstdint>
#include "rex/graphics/metal/metal_fetch_static_info.h"
using namespace rex::graphics::metal;
int main(){
 constexpr uint64_t vs[]={0x3162B3C74069B17Cull,0x0BA0696DC3414364ull,0xDFA00DACD3B85296ull,0x942C202206F2CFD8ull};
 constexpr uint64_t ps[]={0x630203E9EBA7B619ull,0x8E57005DE6EA28EDull,0x5F7313312A912C24ull,0x5F7313312A912C24ull};
 constexpr uint32_t expected[]={0x0080000Fu,0x0080000Fu,0x00801FFFu,0x00801FFFu};
 for(int i=0;i<4;i++){
  assert(Doa4VertexBoolExpected(vs[i])==expected[i]);assert(Doa4VertexBoolPair(vs[i],ps[i]));
  assert(!Doa4VertexBoolPair(vs[i],0));
  uint32_t bm[8]={expected[i]};
  const uint32_t mask=Doa4VertexBoolMask(vs[i],2,bm);assert(mask==(expected[i]&0x7FFu));
  assert(!Doa4VertexBoolMask(vs[i],0,bm));assert(!Doa4VertexBoolMask(vs[i],1,bm));
  for(unsigned bit=0;bit<256;bit++){bm[bit/32]^=1u<<(bit%32);assert(!Doa4VertexBoolMask(vs[i],1,bm));bm[bit/32]^=1u<<(bit%32);}
  for(unsigned order=0;order<16;order++)for(unsigned raw=0;raw<2048;raw++){
   const uint32_t base=(1u<<16)|order;
   uint32_t val=0;
   const uint32_t key=EncodeDoa4VertexBoolOrderKey(base,mask,raw);
   assert(key && key!=base && key<0x20000u);
   assert((key&15u)==order && (key&(1u<<16)));
   assert(StripDoa4VertexBoolOrderKey(key)==base);
   assert(DecodeDoa4VertexBoolOrderKey(key,mask,val)&&val==(raw&mask));
   // b23 is truly dynamic and never part of the key.
   assert(EncodeDoa4VertexBoolOrderKey(base,mask,raw|(1u<<23))==key);
   assert(!DecodeDoa4VertexBoolOrderKey(base,mask,val));
   assert(!EncodeDoa4VertexBoolOrderKey(key,mask,raw));
   assert(!EncodeDoa4VertexBoolOrderKey(order,mask,raw));
   assert(!EncodeDoa4VertexBoolOrderKey(base,mask|(1u<<23),raw));
   // Reconstructing value from an emitted key must match every branch bit.
   assert(DecodeDoa4VertexBoolOrderKey(key,mask,val));
   for(unsigned b=0;b<11;b++)if(mask&(1u<<b))assert(bool(val&(1u<<b))==bool(raw&(1u<<b)));
  }
 }
 assert(!Doa4VertexBoolExpected(0));assert(!Doa4VertexBoolPair(0,ps[0]));
}
'''
with tempfile.TemporaryDirectory(prefix='doa4-vertex-bool-') as tmp:
    exe=Path(tmp)/'proof'
    subprocess.run(['clang++','-std=c++17','-O2','-I',str(sdk/'include'),'-x','c++','-','-o',str(exe)],input=code,text=True,check=True)
    subprocess.run([str(exe)],check=True)
print('Exact vertex bool hash-pair keys, exhaustive 131072 order/value combinations, 1024 malformed bitmap guards and late fallback passed')
