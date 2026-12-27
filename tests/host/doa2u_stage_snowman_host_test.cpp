// Host test for the Frozen Peaks snowman (src/doa4_doa2u_stage_snowman.h): in which rounds it stands there.
#include <cstdint>
#include <cstdio>
#include <initializer_list>

#include "../../src/doa4_doa2u_stage_snowman.h"

namespace {

int checks = 0, failures = 0;
#define CHECK(c)                                          \
  do {                                                    \
    ++checks;                                             \
    if (!(c)) {                                           \
      ++failures;                                         \
      std::printf("line %d: %s\n", __LINE__, #c);         \
    }                                                     \
  } while (0)

using doa4::doa2u_stages::SnowmanDice;

constexpr uint8_t kVersus = 7u;

// How often it comes in each of the first rounds, over many starts of the game that lie `step` clock ticks apart.
void FirstRounds(uint64_t clock, uint64_t step) {
  constexpr int kStarts = 64000, kRounds = 24;
  int hits[kRounds] = {};
  int both = 0;
  for (int s = 0; s < kStarts; ++s) {
    SnowmanDice dice(false, clock + uint64_t(s) * step);
    bool first = false;
    for (int r = 0; r < kRounds; ++r) {
      const bool there = dice.NextRound(kVersus);
      hits[r] += there ? 1 : 0;
      if (r == 0) first = there;
      if (r == 1 && first && there) ++both;
    }
  }
  // 1 in 16 is 4000 of 64000, with a standard deviation of 61; five of them are allowed.
  for (int r = 0; r < kRounds; ++r) CHECK(hits[r] > 3694 && hits[r] < 4306);
  // Two in a row: 1 in 256, 250 of 64000, standard deviation 16.
  CHECK(both > 170 && both < 330);
}

// One long evening from one start.
void ManyRounds() {
  for (uint64_t clock : {uint64_t(0), uint64_t(1), uint64_t(133449408000000000)}) {
    SnowmanDice dice(false, clock);
    int hits = 0;
    for (int r = 0; r < 64000; ++r) hits += dice.NextRound(kVersus) ? 1 : 0;
    CHECK(hits > 3694 && hits < 4306);
  }
}

void ScriptedRunsAreAllTheSame() {
  SnowmanDice a(true, 1u), b(true, 987654321u);
  uint32_t old = 0x51A7C32Du;  // the rounds the recordings made so far had
  int first = 0;
  for (int r = 1; r <= 2000; ++r) {
    old = old * 1664525u + 1013904223u;
    const bool want = ((old >> 16) & 0xFu) == 0u;
    CHECK(a.NextRound(kVersus) == want);
    CHECK(b.NextRound(kVersus) == want);
    if (want && first == 0) first = r;
  }
  CHECK(first == 17);
}

void Modes() {
  // 3 Story, 9 Sparring, 10 Command Training; 4 Time Attack and 6 Survival are fights like any other.
  for (int mode = 0; mode < 256; ++mode) {
    SnowmanDice dice(false, 5u), versus(false, 5u);
    int hits = 0;
    bool same = true;
    for (int r = 0; r < 200; ++r) {
      const bool there = dice.NextRound(static_cast<uint8_t>(mode));
      hits += there ? 1 : 0;
      same = same && there == versus.NextRound(kVersus);
    }
    if (mode == 3 || mode == 9 || mode == 10) {
      CHECK(hits == 0);
    } else {
      CHECK(hits > 0 && same);
    }
  }
  // A round without it counts too: what follows does not hang on the modes played before.
  SnowmanDice a(false, 77u), b(false, 77u);
  for (int r = 0; r < 50; ++r) {
    a.NextRound(9u);
    b.NextRound(kVersus);
  }
  for (int r = 0; r < 200; ++r) CHECK(a.NextRound(kVersus) == b.NextRound(kVersus));
}

}  // namespace

int main() {
  FirstRounds(0u, 1u);
  FirstRounds(133449408000000000u, 1u);
  FirstRounds(133449408000000000u, 10000000u);    // a second apart, in ticks of 100 ns
  FirstRounds(1764244800000000000u, 65536u);
  FirstRounds(1764244800000000000u, 1ull << 32);
  ManyRounds();
  ScriptedRunsAreAllTheSame();
  Modes();
  std::printf("%s: %d checks, %d failures\n", failures ? "FAILED" : "PASSED", checks, failures);
  return failures ? 1 : 0;
}
