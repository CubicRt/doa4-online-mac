// The number tables of the three DOA2U stages as the stage code reads them: one struct per stage, one record per row,
// filled once from the stage's motion.bin (doa4_doa2u_stage_motion.h) when the game starts. The numbers come from the
// player's own files; a stage whose file is missing, damaged or makes no sense is not listed.
#pragma once

#include "doa4_sea_fish_motion.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace doa4::doa2u_stages {

using Point = std::array<float, 3>;         // x, y, z in metres
using ShapePoint = std::array<int16_t, 3>;  // the same in millimetres

// ---- Frozen Peaks (kind 1) ----

// The snow rabbit moves with the keys of the rabbit in DOA4's Waterfall.
struct RabbitClip {
  uint16_t offset;  // its first key
  uint16_t count;
  float fps;  // keys a second
};
struct RabbitKey {
  int16_t root_y_10k;      // metres * 10000
  int16_t fwd_step_10k;    // metres a 1/60 s * 10000
  int16_t rot_mrad[17][3]; // radians * 1000
};
inline constexpr uint32_t kRabbitBones = 15;
// The clips in the file's order.
enum RabbitClipId : uint8_t { kSitIdle, kSitLook, kSingleHop, kHopStart, kHopLoop, kHopLand, kStandUp, kRabbitClips };

struct GroundPoint {
  float x, z;
};

struct FrozenPeaksTables {
  std::array<RabbitClip, kRabbitClips> rabbit_clips{};
  std::array<RabbitKey, 373> rabbit_keys{};
  std::array<GroundPoint, 9> cliff_rim{};  // from left to right
  std::array<GroundPoint, 5> crystals{};
  std::array<GroundPoint, 3> slope_edge{};  // where the snow slope below the rim ends on the right; from the rim outwards
  std::array<Point, 2> suns{};              // of the upper and of the lower stage
  std::array<uint32_t, 8> spark_colors{};   // of ice dust and crystal splinters, 0xRRGGBB
  std::array<uint8_t, kRabbitBones> rabbit_parents{};  // the bone each bone hangs on; the first one on itself
};

// ---- New Zack Island (kind 2) ----

struct ZackIslandTables {
  std::array<Point, 6> palm_trunks{};
  std::array<Point, 6> palm_crowns{};
  Point sun{};
};

// ---- Aquarium (kind 3) ----

inline constexpr uint32_t kFishSpecies = 18;
inline constexpr uint32_t kFishSchools = 38;
inline constexpr uint32_t kBigSwimmers = 4;  // three sharks, then the whale shark

struct FishSchool {
  uint8_t species_idx;
  uint8_t count;
  uint16_t pt_start, pt_count;  // its closed path in school_paths
  uint16_t copy_offset;         // its first fish among those of its species
  float init_u;                 // where on the path it starts, in path points
  float speed, du_step;
  float spread_xz, spread_y;
  float scale_min, scale_max;
};
struct BigSwimmer {
  uint16_t pt_start, pt_count;  // its closed path in big_paths
  float speed;
  int32_t freq;  // of the wave through its body: 65536ths of a turn a 1/60 s
  float amp, scale, fade_r;
  uint8_t axis;  // 0: the wave goes up and down, 1: from side to side
  uint8_t can_roll;
};

// An animal's points in each of its poses.
struct Shape {
  uint32_t points = 0;
  std::vector<ShapePoint> all;  // pose after pose
  const ShapePoint* Pose(uint32_t pose) const { return &all[size_t(pose) * points]; }
};
inline constexpr uint32_t kBigPoses = 5, kSpecialPoses = 11;

struct AquariumTables {
  std::array<int16_t, kFishSpecies> species_counts{};  // how many fish the model of each species holds
  std::array<FishSchool, kFishSchools> schools{};
  std::array<Point, 149> school_paths{};
  std::array<BigSwimmer, kBigSwimmers> big_swimmers{};
  std::array<Point, 64> big_paths{};
  std::array<Shape, kBigSwimmers> big_bodies{};     // kBigPoses each
  std::array<Shape, kBigSwimmers> big_caustics{};   // the light on their backs, kBigPoses each
  Shape special_body{};                             // kSpecialPoses
  std::array<Point, 11> special_waypoints{};
  std::array<Point, 10> jellyfish{};
  std::array<std::array<float, 2>, 4> chain_anchors{};  // x of the right and of the left end
  sea_fish::MotionParams motion_open_water{}, motion_under_glass{};  // how fast the schools are and how they bunch
  std::array<float, 8> godray_drift{};  // how far the picture of each curtain of light moves in a frame
};

// The tables of the stages of this process. `kind` is the word at +0x38 of a stage's stage_dat.bin.
struct StageTables {
  std::unique_ptr<const FrozenPeaksTables> frozen_peaks;  // kind 1
  std::unique_ptr<const ZackIslandTables> zack_island;    // kind 2
  std::unique_ptr<const AquariumTables> aquarium;         // kind 3

  bool Has(uint32_t kind) const;

  // Takes in motion.bin of the stage folder `dir`. False when that stage cannot be shown, with the reason in `why`;
  // nothing has changed then. A second stage of one kind is checked too, and the tables of the first are kept.
  bool Load(const std::filesystem::path& dir, uint32_t kind, std::string* why);
};

}  // namespace doa4::doa2u_stages
