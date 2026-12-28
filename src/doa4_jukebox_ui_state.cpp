#include "doa4_jukebox_ui_state.h"

#include <algorithm>
#include <array>
#include <unordered_set>
#include <utility>

namespace doa4::jukebox_ui {

namespace {

using jukebox::Batch;
using jukebox::Game;
using jukebox::PlayOrder;
using jukebox::Preset;
using jukebox::SlotConfig;
using jukebox::SlotMode;
using jukebox::StoryMode;
using jukebox::TrackInfo;
using jukebox::VersusMode;

constexpr int kLeftRowCount = static_cast<int>(LeftRow::kCount);
constexpr int kGameCount = static_cast<int>(Game::kCount);

constexpr std::array<Preset, 6> kUserPresets = {
    Preset::kRetailDefault,
    Preset::kDoa4,
    Preset::kDoa2u,
    Preset::kDoa3,
    Preset::kDoaX2,
    Preset::kAllGames,
};

void SortAndDedupe(std::vector<std::string>& ids) {
  ids.erase(std::remove_if(ids.begin(), ids.end(),
                           [](const std::string& s) { return s.empty(); }),
            ids.end());
  std::sort(ids.begin(), ids.end());
  ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
}

}  // namespace

const char* PresetLabel(Preset preset) {
  switch (preset) {
    case Preset::kRetailDefault: return "Retail Default";
    case Preset::kDoa4: return "DOA4";
    case Preset::kDoa2u: return "DOA2U";
    case Preset::kDoa3: return "DOA3";
    case Preset::kDoaX2: return "DOAX2";
    case Preset::kAllGames: return "All Games";
    case Preset::kCustom: return "Custom";
  }
  return "Retail Default";
}

const char* PlayOrderLabel(PlayOrder order) {
  return (order == PlayOrder::kShuffle) ? "Shuffle" : "In Order";
}

const char* VersusModeLabel(VersusMode mode) {
  return (mode == VersusMode::kPlaylist) ? "Jukebox Playlist" : "Retail Round-Robin";
}

const char* StoryModeLabel(StoryMode mode) {
  return (mode == StoryMode::kPlaylist) ? "Jukebox Playlist" : "Retail Fighter Themes";
}

const char* SlotModeLabel(SlotMode mode) {
  switch (mode) {
    case SlotMode::kDefault: return "Default";
    case SlotMode::kPlaylist: return "Playlist";
    case SlotMode::kPinned: return "Pick Track...";
  }
  return "Default";
}

const char* OnlineSlotModeLabel(SlotMode mode) {
  switch (mode) {
    case SlotMode::kDefault: return "Same as Main";
    case SlotMode::kPlaylist: return "Playlist";
    case SlotMode::kPinned: return "Pick Track...";
  }
  return "Same as Main";
}

void UiState::Init(const jukebox::Config& cfg, std::vector<TrackInfo> all_tracks) {
  initial_config_ = cfg;
  config_ = cfg;
  pane_ = Pane::kLeft;
  left_row_ = static_cast<int>(LeftRow::kPreset);
  active_tab_ = Game::kDoa4;
  right_cursor_.fill(0);
  picker_target_ = PickerTarget::kNone;
  reset_armed_ = false;
  previewing_track_id_.clear();
  closed_ = false;
  LoadTracksInternal(std::move(all_tracks));
}

bool UiState::MenuConfigChanged() const noexcept {
  if (config_.menu_slot.mode != initial_config_.menu_slot.mode ||
      config_.menu_slot.track_id != initial_config_.menu_slot.track_id) {
    return true;
  }
  if (config_.menu_slot.mode == SlotMode::kPlaylist) {
    return config_.enabled_games != initial_config_.enabled_games ||
           config_.disabled_tracks != initial_config_.disabled_tracks ||
           config_.enabled_tracks_override != initial_config_.enabled_tracks_override ||
           config_.play_order != initial_config_.play_order;
  }
  return false;
}

void UiState::RefreshTracks(std::vector<TrackInfo> all_tracks) {
  LoadTracksInternal(std::move(all_tracks));
}

void UiState::LoadTracksInternal(std::vector<TrackInfo> all_tracks) {
  for (auto& bucket : tracks_by_game_) bucket.clear();
  for (TrackInfo& t : all_tracks) {
    const size_t gi = static_cast<size_t>(t.game);
    if (gi < tracks_by_game_.size()) {
      tracks_by_game_[gi].push_back(std::move(t));
    }
  }
  for (int i = 0; i < kGameCount; ++i) {
    ClampCursor(static_cast<Game>(i));
  }
}

void UiState::ClampCursor(Game game) {
  const size_t gi = static_cast<size_t>(game);
  if (gi >= tracks_by_game_.size()) return;
  const int count = static_cast<int>(tracks_by_game_[gi].size());
  if (count <= 0) {
    right_cursor_[gi] = 0;
  } else {
    right_cursor_[gi] = std::clamp(right_cursor_[gi], 0, count - 1);
  }
}

void UiState::CyclePreset(int delta, StepResult& res) {
  int idx = -1;
  for (size_t i = 0; i < kUserPresets.size(); ++i) {
    if (kUserPresets[i] == config_.preset) {
      idx = static_cast<int>(i);
      break;
    }
  }
  const int count = static_cast<int>(kUserPresets.size());
  int next_idx = 0;
  if (idx < 0) {
    next_idx = (delta < 0) ? (count - 1) : 0;
  } else {
    next_idx = (idx + count + (delta < 0 ? -1 : 1)) % count;
  }
  jukebox::ApplyPreset(config_, kUserPresets[static_cast<size_t>(next_idx)]);
  res.config_changed = true;
}

void UiState::CycleSlotMode(SlotConfig& slot, int delta, StepResult& res) {
  const int cur = static_cast<int>(slot.mode);
  const int next = (cur + 3 + (delta < 0 ? -1 : 1)) % 3;
  slot.mode = static_cast<SlotMode>(next);
  res.config_changed = true;
}

SlotConfig* UiState::ActivePickerSlot() noexcept {
  switch (picker_target_) {
    case PickerTarget::kMainMenu: return &config_.menu_slot;
    case PickerTarget::kOnlineMenu: return &config_.online_slot;
    case PickerTarget::kSparring: return &config_.sparring_slot;
    case PickerTarget::kNone: return nullptr;
  }
  return nullptr;
}

StepResult UiState::HandleAction(Action action) {
  StepResult res;
  if (closed_) return res;

  if (action != Action::kConfirm) {
    if (action == Action::kCancel && picker_target_ == PickerTarget::kNone && reset_armed_) {
      reset_armed_ = false;
      return res;
    }
    reset_armed_ = false;
  }

  switch (action) {
    case Action::kTabPrev: {
      const int cur = static_cast<int>(active_tab_);
      active_tab_ = static_cast<Game>((cur + kGameCount - 1) % kGameCount);
      ClampCursor(active_tab_);
      break;
    }
    case Action::kTabNext: {
      const int cur = static_cast<int>(active_tab_);
      active_tab_ = static_cast<Game>((cur + 1) % kGameCount);
      ClampCursor(active_tab_);
      break;
    }
    case Action::kToggleGame:
      return ToggleCurrentGameEnabled();
    case Action::kSwitchPane:
      if (picker_target_ == PickerTarget::kNone) {
        pane_ = (pane_ == Pane::kLeft) ? Pane::kRight : Pane::kLeft;
      }
      break;
    case Action::kUp:
      if (pane_ == Pane::kLeft) {
        left_row_ = (left_row_ + kLeftRowCount - 1) % kLeftRowCount;
      } else {
        const size_t gi = static_cast<size_t>(active_tab_);
        if (right_cursor_[gi] > 0) --right_cursor_[gi];
      }
      break;
    case Action::kDown:
      if (pane_ == Pane::kLeft) {
        left_row_ = (left_row_ + 1) % kLeftRowCount;
      } else {
        const size_t gi = static_cast<size_t>(active_tab_);
        const int max_idx = static_cast<int>(tracks_by_game_[gi].size()) - 1;
        if (right_cursor_[gi] < max_idx) ++right_cursor_[gi];
      }
      break;
    case Action::kLeft:
    case Action::kRight: {
      const int delta = (action == Action::kLeft) ? -1 : 1;
      if (pane_ == Pane::kRight) {
        if (delta < 0 && picker_target_ == PickerTarget::kNone) {
          pane_ = Pane::kLeft;
        }
        break;
      }
      switch (static_cast<LeftRow>(left_row_)) {
        case LeftRow::kPreset:
          CyclePreset(delta, res);
          break;
        case LeftRow::kPlayOrder:
          config_.play_order = (config_.play_order == PlayOrder::kInOrder) ? PlayOrder::kShuffle
                                                                            : PlayOrder::kInOrder;
          res.config_changed = true;
          break;
        case LeftRow::kFightBgm:
          config_.versus_mode = (config_.versus_mode == VersusMode::kRetail) ? VersusMode::kPlaylist
                                                                             : VersusMode::kRetail;
          res.config_changed = true;
          break;
        case LeftRow::kKeepCrashClub:
          config_.keep_crash_club = !config_.keep_crash_club;
          res.config_changed = true;
          break;
        case LeftRow::kKeepHaloStage:
          config_.keep_halo_stage = !config_.keep_halo_stage;
          res.config_changed = true;
          break;
        case LeftRow::kStoryBgm:
          config_.story_time_attack_mode =
              (config_.story_time_attack_mode == StoryMode::kRetail) ? StoryMode::kPlaylist
                                                                     : StoryMode::kRetail;
          res.config_changed = true;
          break;
        case LeftRow::kMainMenu:
          CycleSlotMode(config_.menu_slot, delta, res);
          break;
        case LeftRow::kOnlineMenu:
          CycleSlotMode(config_.online_slot, delta, res);
          break;
        case LeftRow::kSparring:
          CycleSlotMode(config_.sparring_slot, delta, res);
          break;
        case LeftRow::kReset:
          if (delta > 0) pane_ = Pane::kRight;
          break;
        case LeftRow::kCount:
          break;
      }
      break;
    }
    case Action::kConfirm:
      if (pane_ == Pane::kLeft) {
        switch (static_cast<LeftRow>(left_row_)) {
          case LeftRow::kPreset:
            CyclePreset(1, res);
            break;
          case LeftRow::kPlayOrder:
            config_.play_order = (config_.play_order == PlayOrder::kInOrder) ? PlayOrder::kShuffle
                                                                              : PlayOrder::kInOrder;
            res.config_changed = true;
            break;
          case LeftRow::kFightBgm:
            config_.versus_mode = (config_.versus_mode == VersusMode::kRetail)
                                      ? VersusMode::kPlaylist
                                      : VersusMode::kRetail;
            res.config_changed = true;
            break;
          case LeftRow::kKeepCrashClub:
            config_.keep_crash_club = !config_.keep_crash_club;
            res.config_changed = true;
            break;
          case LeftRow::kKeepHaloStage:
            config_.keep_halo_stage = !config_.keep_halo_stage;
            res.config_changed = true;
            break;
          case LeftRow::kStoryBgm:
            config_.story_time_attack_mode =
                (config_.story_time_attack_mode == StoryMode::kRetail) ? StoryMode::kPlaylist
                                                                       : StoryMode::kRetail;
            res.config_changed = true;
            break;
          case LeftRow::kMainMenu:
            picker_target_ = PickerTarget::kMainMenu;
            pane_ = Pane::kRight;
            break;
          case LeftRow::kOnlineMenu:
            picker_target_ = PickerTarget::kOnlineMenu;
            pane_ = Pane::kRight;
            break;
          case LeftRow::kSparring:
            picker_target_ = PickerTarget::kSparring;
            pane_ = Pane::kRight;
            break;
          case LeftRow::kReset:
            if (!reset_armed_) {
              reset_armed_ = true;
            } else {
              reset_armed_ = false;
              config_ = jukebox::DefaultConfig();
              res.config_changed = true;
              res.reset_triggered = true;
            }
            break;
          case LeftRow::kCount:
            break;
        }
      } else {
        if (ImportedCount(active_tab_) == 0) break;
        const size_t gi = static_cast<size_t>(active_tab_);
        const auto& list = tracks_by_game_[gi];
        const int idx = right_cursor_[gi];
        if (idx < 0 || idx >= static_cast<int>(list.size())) break;
        const TrackInfo& track = list[static_cast<size_t>(idx)];
        if (!track.available) break;

        if (SlotConfig* slot = ActivePickerSlot()) {
          slot->mode = SlotMode::kPinned;
          slot->track_id = track.id;
          picker_target_ = PickerTarget::kNone;
          pane_ = Pane::kLeft;
          res.config_changed = true;
          res.picker_assigned = true;
        } else {
          const bool next_on = !jukebox::IsTrackEnabled(config_, track);
          jukebox::SetTrackEnabled(config_, track, next_on);
          res.config_changed = true;
        }
      }
      break;
    case Action::kPreview: {
      if (pane_ != Pane::kRight || ImportedCount(active_tab_) == 0) {
        if (!previewing_track_id_.empty()) {
          res.toggle_preview_track_id = previewing_track_id_;
          previewing_track_id_.clear();
          res.stop_preview = true;
          res.restore_menu_bgm = true;
        }
        break;
      }
      const size_t gi = static_cast<size_t>(active_tab_);
      const auto& list = tracks_by_game_[gi];
      const int idx = right_cursor_[gi];
      if (idx < 0 || idx >= static_cast<int>(list.size())) break;
      const TrackInfo& track = list[static_cast<size_t>(idx)];
      if (!track.available) break;

      res.toggle_preview_track_id = track.id;
      if (previewing_track_id_ == track.id) {
        previewing_track_id_.clear();
        res.stop_preview = true;
        res.restore_menu_bgm = true;
      } else {
        previewing_track_id_ = track.id;
      }
      break;
    }
    case Action::kCancel:
      if (picker_target_ != PickerTarget::kNone) {
        picker_target_ = PickerTarget::kNone;
        pane_ = Pane::kLeft;
        res.picker_cancelled = true;
      } else {
        closed_ = true;
        res.close = true;
        res.save_config = true;
        res.stop_preview = true;
        res.restore_menu_bgm = true;
        res.menu_config_changed = MenuConfigChanged();
        res.arm_release_guard = true;
      }
      break;
  }
  return res;
}

StepResult UiState::ApplyBatch(Batch batch) {
  StepResult res;
  if (closed_ || ImportedCount(active_tab_) == 0) return res;
  reset_armed_ = false;

  const auto& tracks = tracks_by_game_[static_cast<size_t>(active_tab_)];
  if (tracks.empty()) return res;

  std::unordered_set<std::string> game_ids;
  game_ids.reserve(tracks.size());
  for (const auto& t : tracks) game_ids.insert(t.id);

  std::vector<std::string> next_disabled;
  for (const auto& id : config_.disabled_tracks) {
    if (!game_ids.contains(id)) next_disabled.push_back(id);
  }
  std::vector<std::string> next_override;
  for (const auto& id : config_.enabled_tracks_override) {
    if (!game_ids.contains(id)) next_override.push_back(id);
  }

  switch (batch) {
    case Batch::kAll:
      for (const auto& t : tracks) {
        if (!t.default_in_pool) next_override.push_back(t.id);
      }
      break;
    case Batch::kBattleDefaults:
      break;
    case Batch::kNone:
      for (const auto& t : tracks) {
        if (t.default_in_pool) next_disabled.push_back(t.id);
      }
      break;
  }

  SortAndDedupe(next_disabled);
  SortAndDedupe(next_override);
  SortAndDedupe(config_.disabled_tracks);
  SortAndDedupe(config_.enabled_tracks_override);

  if (next_disabled != config_.disabled_tracks || next_override != config_.enabled_tracks_override) {
    config_.disabled_tracks = std::move(next_disabled);
    config_.enabled_tracks_override = std::move(next_override);
    config_.preset = Preset::kCustom;
    res.config_changed = true;
  }
  return res;
}

StepResult UiState::ClickLeftRow(int row, int cycle_dir) {
  if (row < 0 || row >= kLeftRowCount) return {};
  if (picker_target_ != PickerTarget::kNone) {
    picker_target_ = PickerTarget::kNone;
  }
  SetLeftRow(row);
  pane_ = Pane::kLeft;
  if (cycle_dir < 0) return HandleAction(Action::kLeft);
  if (cycle_dir > 0) return HandleAction(Action::kRight);
  return HandleAction(Action::kConfirm);
}

StepResult UiState::ClickRightTrack(int index, bool right_click_preview) {
  const auto& list = tracks_by_game_[static_cast<size_t>(active_tab_)];
  if (index < 0 || index >= static_cast<int>(list.size())) return {};
  reset_armed_ = false;
  pane_ = Pane::kRight;
  right_cursor_[static_cast<size_t>(active_tab_)] = index;
  return HandleAction(right_click_preview ? Action::kPreview : Action::kConfirm);
}

StepResult UiState::ToggleCurrentGameEnabled() {
  StepResult res;
  if (closed_) return res;
  reset_armed_ = false;
  const size_t gi = static_cast<size_t>(active_tab_);
  const bool next_on = !config_.enabled_games[gi];
  jukebox::SetGameEnabled(config_, active_tab_, next_on);
  res.config_changed = true;
  return res;
}

void UiState::SelectTab(Game game) {
  if (game >= Game::kCount) return;
  reset_armed_ = false;
  active_tab_ = game;
  ClampCursor(game);
}

void UiState::SetPane(Pane pane) {
  if (picker_target_ != PickerTarget::kNone && pane == Pane::kLeft) return;
  reset_armed_ = false;
  pane_ = pane;
}

void UiState::SetLeftRow(int row) {
  if (row < 0 || row >= kLeftRowCount) return;
  if (left_row_ != row) reset_armed_ = false;
  left_row_ = row;
}

void UiState::SetRightCursor(int index) {
  const size_t gi = static_cast<size_t>(active_tab_);
  if (tracks_by_game_[gi].empty()) {
    right_cursor_[gi] = 0;
    return;
  }
  const int next = std::clamp(index, 0, static_cast<int>(tracks_by_game_[gi].size()) - 1);
  if (right_cursor_[gi] != next) reset_armed_ = false;
  right_cursor_[gi] = next;
}

void UiState::SyncPreviewTrack(std::string_view track_id) {
  previewing_track_id_ = std::string(track_id);
}

int UiState::right_cursor(Game game) const noexcept {
  const size_t gi = static_cast<size_t>(game);
  return (gi < right_cursor_.size()) ? right_cursor_[gi] : 0;
}

std::span<const TrackInfo> UiState::TracksFor(Game game) const noexcept {
  const size_t gi = static_cast<size_t>(game);
  if (gi >= tracks_by_game_.size()) return {};
  return tracks_by_game_[gi];
}

size_t UiState::ImportedCount(Game game) const noexcept {
  size_t count = 0;
  for (const auto& t : TracksFor(game)) {
    if (t.available) ++count;
  }
  return count;
}

size_t UiState::ActiveCount(Game game) const noexcept {
  size_t count = 0;
  for (const auto& t : TracksFor(game)) {
    if (t.available && jukebox::IsTrackEnabled(config_, t)) ++count;
  }
  return count;
}

std::string UiState::FindTrackTitle(std::string_view track_id) const {
  if (track_id.empty()) return {};
  for (const auto& bucket : tracks_by_game_) {
    for (const auto& t : bucket) {
      if (t.id == track_id) return t.title;
    }
  }
  return std::string(track_id);
}

}  // namespace doa4::jukebox_ui
