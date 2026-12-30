// Checks for data the DOA2U stage code keeps from one stage load to the next. No game or SDK types, so the host test
// (tests/host/doa2u_stage_guards_host_test.cpp) runs the same code as the game.
//
// Stage data and vertex buffers sit at fixed guest addresses that the next stage reuses. An address kept from an
// earlier load says nothing about what is there now, so both checks below read the memory itself before it is written.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "rollback/rb_announce.h"

namespace doa4::doa2u_stages::guards {

inline constexpr uint32_t kD2ucMagic = 0x44325543u;  // 'D2UC' at stage_dat.bin +0x04
inline constexpr uint32_t kKindFrozenPeaks = 1u;     // +0x38; the only kind with breakable walls and a cliff rim

inline uint32_t ReadBe32(const uint8_t* base, uint32_t addr) {
  const uint8_t* p = base + addr;
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

inline float ReadBeFloat(const uint8_t* base, uint32_t addr) {
  const uint32_t bits = ReadBe32(base, addr);
  float v;
  std::memcpy(&v, &bits, sizeof(v));
  return v;
}

inline void WriteBe32(uint8_t* base, uint32_t addr, uint32_t v) {
  DOA4_RB_ANNOUNCE(base + addr, 4u);
  base[addr] = uint8_t(v >> 24), base[addr + 1u] = uint8_t(v >> 16), base[addr + 2u] = uint8_t(v >> 8), base[addr + 3u] = uint8_t(v);
}

inline void WriteBeFloat(uint8_t* base, uint32_t addr, float v) {
  uint32_t bits;
  std::memcpy(&bits, &v, sizeof(bits));
  WriteBe32(base, addr, bits);
}

// Where a wall backup was taken: the stage data, the tier's block in it, and the wall lists that block points to.
struct WallSource {
  uint32_t dat_ptr = 0u;
  uint32_t block_ptr = 0u;
  uint32_t n_edges = 0u;
  uint32_t p3 = 0u;  // edge vertices
  uint32_t p4 = 0u;  // edges
};

// True only while the same Frozen Peaks tier is still at the address the backup came from. `mapped(addr, size)` says
// whether a guest range can be read.
template <typename MappedFn>
bool WallSourceStillLoaded(const uint8_t* base, const WallSource& s, MappedFn mapped) {
  if (base == nullptr || s.dat_ptr == 0u || s.block_ptr == 0u || !mapped(s.dat_ptr, 0x40u)) return false;
  if (ReadBe32(base, s.dat_ptr + 0x04u) != kD2ucMagic) return false;
  if (ReadBe32(base, s.dat_ptr + 0x38u) != kKindFrozenPeaks) return false;
  if (s.block_ptr != s.dat_ptr && s.block_ptr != s.dat_ptr + ReadBe32(base, s.dat_ptr + 0x34u)) return false;
  if (!mapped(s.block_ptr, 0x30u) || ReadBe32(base, s.block_ptr + 0x14u) != s.n_edges) return false;
  const uint32_t sec = s.block_ptr + ReadBe32(base, s.block_ptr + 0x08u);
  if (!mapped(sec, 0x14u)) return false;
  return sec + ReadBe32(base, sec + 0x0Cu) == s.p3 && sec + ReadBe32(base, sec + 0x10u) == s.p4;
}

// One vertex of a floor that fighters press dents into, as it was when the stage was loaded.
struct FloorVert {
  uint32_t vo = 0u;  // guest address; +0 x, +4 y, +8 z, +12 packed normal
  float x = 0.0f, base_y = 0.0f, z = 0.0f;
  float nx = 0.0f, ny = 1.0f, nz = 0.0f;
  uint32_t base_hend3n = 0u;
  float depth = 0.0f;  // how far it is pressed in; the buffer then holds base_y - depth
};

// Puts one vertex back to its height and normal at load.
inline void RestoreFloorVert(uint8_t* base, FloorVert& v) {
  v.depth = 0.0f;
  WriteBeFloat(base, v.vo + 4u, v.base_y);
  WriteBe32(base, v.vo + 12u, v.base_hend3n);
}

// Takes up a floor again after its pointers were cleared. Returns false, with nothing written, when the buffer is not
// the floor `verts` came from: the caller then takes a new snapshot. Otherwise the clean heights are kept (never read
// back from a pressed floor), depths follow what the buffer holds (0 after a fresh load), and `reset` smooths it.
template <typename Verts>
bool RebindFloor(uint8_t* base, Verts& verts, bool reset) {
  if (base == nullptr || verts.empty()) return false;
  for (const FloorVert& v : verts) {
    const float y = ReadBeFloat(base, v.vo + 4u);
    if (ReadBeFloat(base, v.vo + 0u) != v.x || ReadBeFloat(base, v.vo + 8u) != v.z ||
        (y != v.base_y && y != v.base_y - v.depth)) {
      return false;
    }
  }
  for (FloorVert& v : verts) {
    if (ReadBeFloat(base, v.vo + 4u) == v.base_y) {
      v.depth = 0.0f;
    } else if (reset) {
      RestoreFloorVert(base, v);
    }
  }
  return true;
}

// The chunk a floor buffer goes into: the one holding its snapshot, else a new one, else (all used) one that is not
// bound. Returns chunks.size() when none is free.
template <typename Chunks>
size_t PickFloorChunk(const Chunks& chunks, size_t count, uint32_t addr) {
  for (size_t i = 0; i < count; ++i) {
    if (chunks[i].snap_vb_addr == addr) return i;
  }
  if (count < chunks.size()) return count;
  for (size_t i = 0; i < count; ++i) {
    if (chunks[i].vb_addr == 0u) return i;
  }
  return chunks.size();
}

}  // namespace doa4::doa2u_stages::guards
