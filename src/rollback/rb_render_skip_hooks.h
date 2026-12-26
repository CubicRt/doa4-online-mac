// Runtime bridge for rollback pure-render skipping & optional per-phase profiling (DOA4_RB_PROFILE=1).
// Compiles cleanly on both DOA4_ROLLBACK and plain builds (no-op inline stubs when !DOA4_ROLLBACK).
#pragma once

#include <cstdint>

#include "rollback/rb_render_skip.h"

namespace doa4::rb::render_skip::hooks {

#if defined(DOA4_ROLLBACK)

bool ProfileEnabled();
uint32_t ActiveSkipMask();
bool ShouldSkipNow(uint32_t bit);
uint64_t NowUs();
void RecordPhase(Phase phase, bool is_discard, uint64_t us);
void LogSummary();

struct ScopedPhase {
  Phase phase;
  bool active;
  bool is_discard;
  uint64_t t0;
  ScopedPhase(Phase p, bool discard);
  ~ScopedPhase();
  ScopedPhase(const ScopedPhase&) = delete;
  ScopedPhase& operator=(const ScopedPhase&) = delete;
};

#else

inline bool ProfileEnabled() { return false; }
inline uint32_t ActiveSkipMask() { return 0u; }
inline bool ShouldSkipNow(uint32_t) { return false; }
inline uint64_t NowUs() { return 0u; }
inline void RecordPhase(Phase, bool, uint64_t) {}
inline void LogSummary() {}

struct ScopedPhase {
  ScopedPhase(Phase, bool) {}
  ~ScopedPhase() = default;
};

#endif

}  // namespace doa4::rb::render_skip::hooks
