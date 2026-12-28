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

enum class Page : uint8_t {
  kModes = 0,
  kScreens = 1,
  kPlaylist = 2,
  kCount = 3,
};

enum class ModeRow : uint8_t {
  kPreset = 0,
  kPlayOrder = 1,
  kFightBgm = 2,
  kStoryBgm = 3,
  kKeepCrashClub = 4,
  kKeepHaloStage = 5,
  kReset = 6,
  kCount = 7,
};

enum class ScreenRow : uint8_t {
  kMainMenu = 0,
  kCharSelect = 1,
  kOnlineMenu = 2,
  kSparring = 3,
  kCount = 4,
};

enum class PlaylistFocus : uint8_t {
  kGames = 0,
  kToolbar = 1,
  kTracks = 2,
};

enum class ToolbarItem : uint8_t {
  kPoolToggle = 0,
  kAll = 1,
  kBattleDefaults = 2,
  kNone = 3,
  kCount = 4,
};

enum class PickerTarget : uint8_t {
  kNone = 0,
  kMainMenu = 1,
  kCharSelect = 2,
  kOnlineMenu = 3,
  kSparring = 4,
};

enum class Action : uint8_t {
  kUp,
  kDown,
  kLeft,
  kRight,
  kConfirm,
  kPreview,
  kToggleGame,
  kPagePrev,
  kPageNext,
  kFocusToolbar,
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
  std::optional<jukebox::Batch> batch_applied;
};

const char* PageLabel(Page page);
const char* PresetLabel(jukebox::Preset preset);
const char* PlayOrderLabel(jukebox::PlayOrder order);
const char* VersusModeLabel(jukebox::VersusMode mode);
const char* StoryModeLabel(jukebox::StoryMode mode);
const char* SlotModeLabel(jukebox::SlotMode mode);
const char* InheritSlotModeLabel(jukebox::SlotMode mode);
const char* PickerTargetLabel(PickerTarget target);

class UiState {
 public:
  void Init(const jukebox::Config& cfg, std::vector<jukebox::TrackInfo> all_tracks);
  void RefreshTracks(std::vector<jukebox::TrackInfo> all_tracks);

  StepResult HandleAction(Action action);
  StepResult ApplyBatch(jukebox::Batch batch);
  StepResult ClickModeRow(int row, int cycle_dir = 0);
  StepResult ClickScreenRow(int row, int cycle_dir = 0);
  StepResult ClickGameRail(jukebox::Game game);
  StepResult ClickToolbar(ToolbarItem item);
  StepResult ClickTrack(int index, bool right_click_preview = false);
  StepResult ToggleCurrentGameEnabled();

  void SelectPage(Page page);
  void SelectGame(jukebox::Game game);
  void SetModeRow(int row);
  void SetScreenRow(int row);
  void SetPlaylistFocus(PlaylistFocus focus);
  void SetToolbarItem(ToolbarItem item);
  void SetTrackCursor(int index);
  void SyncPreviewTrack(std::string_view track_id);

  const jukebox::Config& config() const noexcept { return config_; }
  Page page() const noexcept { return page_; }
  int mode_row() const noexcept { return mode_row_; }
  int screen_row() const noexcept { return screen_row_; }
  jukebox::Game active_game() const noexcept { return active_game_; }
  PlaylistFocus playlist_focus() const noexcept { return playlist_focus_; }
  ToolbarItem toolbar_item() const noexcept { return toolbar_item_; }
  int track_cursor(jukebox::Game game) const noexcept;
  int track_cursor() const noexcept { return track_cursor(active_game_); }
  PickerTarget picker_target() const noexcept { return picker_target_; }
  bool reset_armed() const noexcept { return reset_armed_; }
  bool is_closed() const noexcept { return closed_; }
  const std::string& previewing_track_id() const noexcept { return previewing_track_id_; }

  std::span<const jukebox::TrackInfo> TracksFor(jukebox::Game game) const noexcept;
  size_t ImportedCount(jukebox::Game game) const noexcept;
  size_t ActiveCount(jukebox::Game game) const noexcept;
  const jukebox::TrackInfo* FindTrack(std::string_view track_id) const noexcept;
  std::string FindTrackTitle(std::string_view track_id) const;

 private:
  void LoadTracksInternal(std::vector<jukebox::TrackInfo> all_tracks);
  bool MenuConfigChanged() const noexcept;
  void ClampCursor(jukebox::Game game);
  void CyclePreset(int delta, StepResult& res);
  void CycleSlotMode(jukebox::SlotConfig& slot, int delta, StepResult& res);
  void OpenPicker(PickerTarget target);
  jukebox::SlotConfig* SlotForScreenRow(int row) noexcept;
  const jukebox::SlotConfig* SlotForScreenRow(int row) const noexcept;
  jukebox::SlotConfig* ActivePickerSlot() noexcept;

  jukebox::Config initial_config_ = jukebox::DefaultConfig();
  jukebox::Config config_ = jukebox::DefaultConfig();
  std::array<std::vector<jukebox::TrackInfo>, static_cast<size_t>(jukebox::Game::kCount)>
      tracks_by_game_{};
  Page page_ = Page::kModes;
  int mode_row_ = static_cast<int>(ModeRow::kPreset);
  int screen_row_ = static_cast<int>(ScreenRow::kMainMenu);
  jukebox::Game active_game_ = jukebox::Game::kDoa4;
  PlaylistFocus playlist_focus_ = PlaylistFocus::kTracks;
  ToolbarItem toolbar_item_ = ToolbarItem::kAll;
  std::array<int, static_cast<size_t>(jukebox::Game::kCount)> track_cursor_{};
  PickerTarget picker_target_ = PickerTarget::kNone;
  bool reset_armed_ = false;
  std::string previewing_track_id_;
  bool closed_ = false;
};

}  // namespace doa4::jukebox_ui
