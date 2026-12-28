// Pure, SDK-free state machine for DOA4's fullscreen Jukebox UI.
// Host-tested via tests/host/jukebox_ui_host_test.cpp.
// Cross-platform C++23 (no rex/ SDK, Windows, or ImGui headers).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "doa4_jukebox_catalog.h"
#include "doa4_jukebox_config.h"

namespace doa4::jukebox_ui {

enum class Pane : uint8_t {
  kLeft,
  kRight,
};

enum class LeftRow : uint8_t {
  kPreset = 0,
  kPlayOrder = 1,
  kFightBgm = 2,
  kKeepCrashClub = 3,
  kKeepHaloStage = 4,
  kStoryBgm = 5,
  kMainMenu = 6,
  kOnlineMenu = 7,
  kSparring = 8,
  kReset = 9,
  kCount = 10,
};

enum class PickerTarget : uint8_t {
  kNone,
  kMainMenu,
  kOnlineMenu,
  kSparring,
};

enum class Action : uint8_t {
  kUp,
  kDown,
  kLeft,
  kRight,
  kConfirm,
  kPreview,
  kToggleGame,
  kTabPrev,
  kTabNext,
  kSwitchPane,
  kCancel,
};

struct StepResult {
  bool config_changed = false;
  bool save_config = false;
  bool close = false;
  bool stop_preview = false;
  bool restore_menu_bgm = false;
  bool menu_config_changed = false;
  bool arm_release_guard = false;
  std::optional<std::string> toggle_preview_track_id;
  bool reset_triggered = false;
  bool picker_assigned = false;
  bool picker_cancelled = false;
};

const char* PresetLabel(jukebox::Preset preset);
const char* PlayOrderLabel(jukebox::PlayOrder order);
const char* VersusModeLabel(jukebox::VersusMode mode);
const char* StoryModeLabel(jukebox::StoryMode mode);
const char* SlotModeLabel(jukebox::SlotMode mode);
const char* OnlineSlotModeLabel(jukebox::SlotMode mode);

class UiState {
 public:
  void Init(const jukebox::Config& cfg, std::vector<jukebox::TrackInfo> all_tracks);
  void RefreshTracks(std::vector<jukebox::TrackInfo> all_tracks);

  StepResult HandleAction(Action action);
  StepResult ApplyBatch(jukebox::Batch batch);
  StepResult ClickLeftRow(int row, int cycle_dir = 0);
  StepResult ClickRightTrack(int index, bool right_click_preview = false);
  StepResult ToggleCurrentGameEnabled();

  void SelectTab(jukebox::Game game);
  void SetPane(Pane pane);
  void SetLeftRow(int row);
  void SetRightCursor(int index);
  void SyncPreviewTrack(std::string_view track_id);

  const jukebox::Config& config() const noexcept { return config_; }
  Pane pane() const noexcept { return pane_; }
  int left_row() const noexcept { return left_row_; }
  jukebox::Game active_tab() const noexcept { return active_tab_; }
  int right_cursor(jukebox::Game game) const noexcept;
  int right_cursor() const noexcept { return right_cursor(active_tab_); }
  PickerTarget picker_target() const noexcept { return picker_target_; }
  bool reset_armed() const noexcept { return reset_armed_; }
  bool is_closed() const noexcept { return closed_; }
  const std::string& previewing_track_id() const noexcept { return previewing_track_id_; }

  std::span<const jukebox::TrackInfo> TracksFor(jukebox::Game game) const noexcept;
  size_t ImportedCount(jukebox::Game game) const noexcept;
  size_t ActiveCount(jukebox::Game game) const noexcept;
  std::string FindTrackTitle(std::string_view track_id) const;

 private:
  void LoadTracksInternal(std::vector<jukebox::TrackInfo> all_tracks);
  bool MenuConfigChanged() const noexcept;
  void ClampCursor(jukebox::Game game);
  void CyclePreset(int delta, StepResult& res);
  void CycleSlotMode(jukebox::SlotConfig& slot, int delta, StepResult& res);
  jukebox::SlotConfig* ActivePickerSlot() noexcept;

  jukebox::Config initial_config_ = jukebox::DefaultConfig();
  jukebox::Config config_ = jukebox::DefaultConfig();
  std::array<std::vector<jukebox::TrackInfo>, static_cast<size_t>(jukebox::Game::kCount)>
      tracks_by_game_{};
  Pane pane_ = Pane::kLeft;
  int left_row_ = static_cast<int>(LeftRow::kPreset);
  jukebox::Game active_tab_ = jukebox::Game::kDoa4;
  std::array<int, static_cast<size_t>(jukebox::Game::kCount)> right_cursor_{};
  PickerTarget picker_target_ = PickerTarget::kNone;
  bool reset_armed_ = false;
  std::string previewing_track_id_;
  bool closed_ = false;
};

}  // namespace doa4::jukebox_ui
