// Custom DOA2U stage AFS overlay loader, dedicated Stage Select slots,
// D2UC sloped/wall collision hook, and outdoor sky/lighting env override.
//
// Dedicated stages placed in `<exe_dir>/custom_stages/slots/<name>/` with
// `stage.tp` + `stage_dat.bin` (or `stage_AQU.tp` + `sAQU_dat.bin`) are mounted
// into unused `stg.afs` placeholder slots and appended to Stage Select so
// vanilla Tatami stays untouched and all DOA2U stages can be switched in-game.
// Each folder also holds `motion.bin`, the stage's number tables (doa4_doa2u_stage_tables.h);
// a stage without a good one is not listed. DOA4's own music plays on these stages.
// Stage files directly in `custom_stages/` are not used.

#pragma once

#include <cstdint>
#include <filesystem>

#include <rex/filesystem/file_system.h>
#include <rex/ppc/context.h>

namespace doa4::doa2u_stages {

void Install(rex::filesystem::IFileSystem& vfs, const std::filesystem::path& game_root, uint8_t* guest_base);

// Called from existing 0.4.27 hooks on Stage Select init / preview / banner / tiers:
void OnStageListInit(PPCContext& ctx, uint8_t* base);
void OnStagePreview(PPCContext& ctx, uint8_t* base);
const char16_t* HoveredStageLabel(const uint8_t* base);
bool HoveredStageHasTiers(const uint8_t* base);
bool ToggleHoveredStageTier(PPCContext& ctx, uint8_t* base, int dir);
bool ComputeCustomPreviewCamera(const uint8_t* base, uint32_t tick, float eye[3], float target[3], float& fov_rad);
void ApplyCustomFightCamera(uint8_t* base, uint32_t view_ptr);
void OnSparringReset(PPCContext& ctx, uint8_t* base);
bool IsCustomStageActive(const uint8_t* base);
// The game's own effects volume (0 to 1), which the stages' sounds follow.
void SetHostSeVolume(float vol);

}  // namespace doa4::doa2u_stages
