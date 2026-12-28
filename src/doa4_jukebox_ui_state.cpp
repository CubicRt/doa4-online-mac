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

constexpr int kPageCount = static_cast<int>(Page::kCount);
constexpr int kModeRowCount = static_cast<int>(ModeRow::kCount);
constexpr int kScreenRowCount = static_cast<int>(ScreenRow::kCount);
constexpr int kGameCount = static_cast<int>(Game::kCount);
constexpr int kToolbarCount = static_cast<int>(ToolbarItem::kCount);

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

const char* PageLabel(Page page) {
  switch (page) {
    case Page::kModes: return "MODES";
    case Page::kScreens: return "SCREENS";
    case Page::kPlaylist: return "PLAYLIST";
    case Page::kCount: break;
  }
  return "MODES";
}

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
    case SlotMode::kDefault: return "Retail Default";
    case SlotMode::kPlaylist: return "Jukebox Playlist";
    case SlotMode::kPinned: return "Pinned Track";
  }
  return "Retail Default";
}

const char* InheritSlotModeLabel(SlotMode mode) {
  switch (mode) {
    case SlotMode::kDefault: return "Same as Main Menu";
    case SlotMode::kPlaylist: return "Jukebox Playlist";
    case SlotMode::kPinned: return "Pinned Track";
  }
  return "Same as Main Menu";
}

const char* PickerTargetLabel(PickerTarget target) {
  switch (target) {
    case PickerTarget::kMainMenu: return "Main Menu";
    case PickerTarget::kCharSelect: return "Character Select";
    case PickerTarget::kOnlineMenu: return "DOA Online";
    case PickerTarget::kSparring: return "Sparring";
    case PickerTarget::kNone: break;
  }
  return "";
}

void UiState::Init(const jukebox::Config& cfg, std::vector<TrackInfo> all_tracks) {
  initial_config_ = cfg;
  config_ = cfg;
  page_ = Page::kModes;
  mode_row_ = static_cast<int>(ModeRow::kPreset);
  screen_row_ = static_cast<int>(ScreenRow::kMainMenu);
  active_game_ = Game::kDoa4;
  playlist_focus_ = PlaylistFocus::kTracks;
  toolbar_item_ = ToolbarItem::kAll;
  track_cursor_.fill(0);
  picker_target_ = PickerTarget::kNone;
  reset_armed_ = false;
  previewing_track_id_.clear();
  closed_ = false;
  LoadTracksInternal(std::move(all_tracks));
  if (ImportedCount(active_game_) == 0) {
    playlist_focus_ = PlaylistFocus::kGames;
  }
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
    track_cursor_[gi] = 0;
  } else {
    track_cursor_[gi] = std::clamp(track_cursor_[gi], 0, count - 1);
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

void UiState::OpenPicker(PickerTarget target) {
  picker_target_ = target;
  reset_armed_ = false;
  // Jump straight to the currently pinned track's game and row when available.
  if (const SlotConfig* slot = ActivePickerSlot(); slot && !slot->track_id.empty()) {
    for (int gi = 0; gi < kGameCount; ++gi) {
      const auto& list = tracks_by_game_[static_cast<size_t>(gi)];
      for (size_t idx = 0; idx < list.size(); ++idx) {
        if (list[idx].id == slot->track_id && list[idx].available) {
          active_game_ = static_cast<Game>(gi);
          track_cursor_[static_cast<size_t>(gi)] = static_cast<int>(idx);
          playlist_focus_ = PlaylistFocus::kTracks;
          return;
        }
      }
    }
  }
  if (ImportedCount(active_game_) == 0) {
    active_game_ = Game::kDoa4;
  }
  playlist_focus_ =
      (ImportedCount(active_game_) > 0) ? PlaylistFocus::kTracks : PlaylistFocus::kGames;
}

SlotConfig* UiState::SlotForScreenRow(int row) noexcept {
  switch (static_cast<ScreenRow>(row)) {
    case ScreenRow::kMainMenu: return &config_.menu_slot;
    case ScreenRow::kCharSelect: return &config_.char_select_slot;
    case ScreenRow::kOnlineMenu: return &config_.online_slot;
    case ScreenRow::kSparring: return &config_.sparring_slot;
    case ScreenRow::kCount: break;
  }
  return nullptr;
}

const SlotConfig* UiState::SlotForScreenRow(int row) const noexcept {
  switch (static_cast<ScreenRow>(row)) {
    case ScreenRow::kMainMenu: return &config_.menu_slot;
    case ScreenRow::kCharSelect: return &config_.char_select_slot;
    case ScreenRow::kOnlineMenu: return &config_.online_slot;
    case ScreenRow::kSparring: return &config_.sparring_slot;
    case ScreenRow::kCount: break;
  }
  return nullptr;
}

SlotConfig* UiState::ActivePickerSlot() noexcept {
  switch (picker_target_) {
    case PickerTarget::kMainMenu: return &config_.menu_slot;
    case PickerTarget::kCharSelect: return &config_.char_select_slot;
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

  // ---- Track Picker Sub-Mode (modal full-width browser for assigning a Screen slot) ----
  if (picker_target_ != PickerTarget::kNone) {
    switch (action) {
      case Action::kPagePrev: {
        const int cur = static_cast<int>(active_game_);
        active_game_ = static_cast<Game>((cur + kGameCount - 1) % kGameCount);
        ClampCursor(active_game_);
        if (ImportedCount(active_game_) == 0) playlist_focus_ = PlaylistFocus::kGames;
        break;
      }
      case Action::kPageNext: {
        const int cur = static_cast<int>(active_game_);
        active_game_ = static_cast<Game>((cur + 1) % kGameCount);
        ClampCursor(active_game_);
        if (ImportedCount(active_game_) == 0) playlist_focus_ = PlaylistFocus::kGames;
        break;
      }
      case Action::kFocusToolbar:
        if (playlist_focus_ == PlaylistFocus::kGames && ImportedCount(active_game_) > 0) {
          playlist_focus_ = PlaylistFocus::kTracks;
        } else {
          playlist_focus_ = PlaylistFocus::kGames;
        }
        break;
      case Action::kUp:
        if (playlist_focus_ == PlaylistFocus::kGames) {
          const int cur = static_cast<int>(active_game_);
          active_game_ = static_cast<Game>((cur + kGameCount - 1) % kGameCount);
          ClampCursor(active_game_);
        } else {
          const size_t gi = static_cast<size_t>(active_game_);
          if (track_cursor_[gi] > 0) --track_cursor_[gi];
        }
        break;
      case Action::kDown:
        if (playlist_focus_ == PlaylistFocus::kGames) {
          const int cur = static_cast<int>(active_game_);
          active_game_ = static_cast<Game>((cur + 1) % kGameCount);
          ClampCursor(active_game_);
        } else {
          const size_t gi = static_cast<size_t>(active_game_);
          const int max_idx = static_cast<int>(tracks_by_game_[gi].size()) - 1;
          if (track_cursor_[gi] < max_idx) ++track_cursor_[gi];
        }
        break;
      case Action::kLeft:
        playlist_focus_ = PlaylistFocus::kGames;
        break;
      case Action::kRight:
        if (ImportedCount(active_game_) > 0) {
          playlist_focus_ = PlaylistFocus::kTracks;
        }
        break;
      case Action::kConfirm: {
        if (playlist_focus_ == PlaylistFocus::kGames) {
          if (ImportedCount(active_game_) > 0) {
            playlist_focus_ = PlaylistFocus::kTracks;
          }
          break;
        }
        if (ImportedCount(active_game_) == 0) break;
        const size_t gi = static_cast<size_t>(active_game_);
        const auto& list = tracks_by_game_[gi];
        const int idx = track_cursor_[gi];
        if (idx < 0 || idx >= static_cast<int>(list.size())) break;
        const TrackInfo& track = list[static_cast<size_t>(idx)];
        if (!track.available) break;
        if (SlotConfig* slot = ActivePickerSlot()) {
          slot->mode = SlotMode::kPinned;
          slot->track_id = track.id;
          picker_target_ = PickerTarget::kNone;
          page_ = Page::kScreens;
          res.config_changed = true;
          res.picker_assigned = true;
        }
        break;
      }
      case Action::kPreview: {
        if (playlist_focus_ != PlaylistFocus::kTracks || ImportedCount(active_game_) == 0) {
          if (!previewing_track_id_.empty()) {
            res.toggle_preview_track_id = previewing_track_id_;
            previewing_track_id_.clear();
            res.stop_preview = true;
            res.restore_menu_bgm = true;
          }
          break;
        }
        const size_t gi = static_cast<size_t>(active_game_);
        const auto& list = tracks_by_game_[gi];
        const int idx = track_cursor_[gi];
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
      case Action::kToggleGame:
        break;
      case Action::kCancel:
        picker_target_ = PickerTarget::kNone;
        page_ = Page::kScreens;
        res.picker_cancelled = true;
        break;
    }
    return res;
  }

  // ---- Global Top-Level Page Switching & Cancel ----
  if (action == Action::kPagePrev) {
    const int cur = static_cast<int>(page_);
    SelectPage(static_cast<Page>((cur + kPageCount - 1) % kPageCount));
    return res;
  }
  if (action == Action::kPageNext) {
    const int cur = static_cast<int>(page_);
    SelectPage(static_cast<Page>((cur + 1) % kPageCount));
    return res;
  }
  if (action == Action::kCancel) {
    closed_ = true;
    res.close = true;
    res.save_config = true;
    res.stop_preview = true;
    res.restore_menu_bgm = true;
    res.menu_config_changed = MenuConfigChanged();
    res.arm_release_guard = true;
    return res;
  }

  // ---- Page 1: MODES ----
  if (page_ == Page::kModes) {
    switch (action) {
      case Action::kUp:
        mode_row_ = (mode_row_ + kModeRowCount - 1) % kModeRowCount;
        break;
      case Action::kDown:
        mode_row_ = (mode_row_ + 1) % kModeRowCount;
        break;
      case Action::kLeft:
      case Action::kRight: {
        const int delta = (action == Action::kLeft) ? -1 : 1;
        switch (static_cast<ModeRow>(mode_row_)) {
          case ModeRow::kPreset:
            CyclePreset(delta, res);
            break;
          case ModeRow::kPlayOrder:
            config_.play_order = (config_.play_order == PlayOrder::kInOrder) ? PlayOrder::kShuffle
                                                                              : PlayOrder::kInOrder;
            res.config_changed = true;
            break;
          case ModeRow::kFightBgm:
            config_.versus_mode = (config_.versus_mode == VersusMode::kRetail)
                                      ? VersusMode::kPlaylist
                                      : VersusMode::kRetail;
            res.config_changed = true;
            break;
          case ModeRow::kStoryBgm:
            config_.story_time_attack_mode =
                (config_.story_time_attack_mode == StoryMode::kRetail) ? StoryMode::kPlaylist
                                                                       : StoryMode::kRetail;
            res.config_changed = true;
            break;
          case ModeRow::kKeepCrashClub:
            config_.keep_crash_club = !config_.keep_crash_club;
            res.config_changed = true;
            break;
          case ModeRow::kKeepHaloStage:
            config_.keep_halo_stage = !config_.keep_halo_stage;
            res.config_changed = true;
            break;
          case ModeRow::kReset:
          case ModeRow::kCount:
            break;
        }
        break;
      }
      case Action::kConfirm:
        switch (static_cast<ModeRow>(mode_row_)) {
          case ModeRow::kPreset:
            CyclePreset(1, res);
            break;
          case ModeRow::kPlayOrder:
            config_.play_order = (config_.play_order == PlayOrder::kInOrder) ? PlayOrder::kShuffle
                                                                              : PlayOrder::kInOrder;
            res.config_changed = true;
            break;
          case ModeRow::kFightBgm:
            config_.versus_mode = (config_.versus_mode == VersusMode::kRetail)
                                      ? VersusMode::kPlaylist
                                      : VersusMode::kRetail;
            res.config_changed = true;
            break;
          case ModeRow::kStoryBgm:
            config_.story_time_attack_mode =
                (config_.story_time_attack_mode == StoryMode::kRetail) ? StoryMode::kPlaylist
                                                                       : StoryMode::kRetail;
            res.config_changed = true;
            break;
          case ModeRow::kKeepCrashClub:
            config_.keep_crash_club = !config_.keep_crash_club;
            res.config_changed = true;
            break;
          case ModeRow::kKeepHaloStage:
            config_.keep_halo_stage = !config_.keep_halo_stage;
            res.config_changed = true;
            break;
          case ModeRow::kReset:
            if (!reset_armed_) {
              reset_armed_ = true;
            } else {
              reset_armed_ = false;
              config_ = jukebox::DefaultConfig();
              res.config_changed = true;
              res.reset_triggered = true;
            }
            break;
          case ModeRow::kCount:
            break;
        }
        break;
      case Action::kPreview:
        if (!previewing_track_id_.empty()) {
          res.toggle_preview_track_id = previewing_track_id_;
          previewing_track_id_.clear();
          res.stop_preview = true;
          res.restore_menu_bgm = true;
        }
        break;
      case Action::kToggleGame:
      case Action::kFocusToolbar:
      case Action::kPagePrev:
      case Action::kPageNext:
      case Action::kCancel:
        break;
    }
    return res;
  }

  // ---- Page 2: SCREENS (Main Menu, Character Select, DOA Online, Sparring) ----
  if (page_ == Page::kScreens) {
    switch (action) {
      case Action::kUp:
        screen_row_ = (screen_row_ + kScreenRowCount - 1) % kScreenRowCount;
        break;
      case Action::kDown:
        screen_row_ = (screen_row_ + 1) % kScreenRowCount;
        break;
      case Action::kLeft:
      case Action::kRight:
        if (SlotConfig* slot = SlotForScreenRow(screen_row_)) {
          CycleSlotMode(*slot, (action == Action::kLeft) ? -1 : 1, res);
        }
        break;
      case Action::kConfirm:
        switch (static_cast<ScreenRow>(screen_row_)) {
          case ScreenRow::kMainMenu: OpenPicker(PickerTarget::kMainMenu); break;
          case ScreenRow::kCharSelect: OpenPicker(PickerTarget::kCharSelect); break;
          case ScreenRow::kOnlineMenu: OpenPicker(PickerTarget::kOnlineMenu); break;
          case ScreenRow::kSparring: OpenPicker(PickerTarget::kSparring); break;
          case ScreenRow::kCount: break;
        }
        break;
      case Action::kPreview: {
        const SlotConfig* slot = SlotForScreenRow(screen_row_);
        if (slot && slot->mode == SlotMode::kPinned && !slot->track_id.empty()) {
          if (const TrackInfo* t = FindTrack(slot->track_id); t && t->available) {
            res.toggle_preview_track_id = t->id;
            if (previewing_track_id_ == t->id) {
              previewing_track_id_.clear();
              res.stop_preview = true;
              res.restore_menu_bgm = true;
            } else {
              previewing_track_id_ = t->id;
            }
            break;
          }
        }
        if (!previewing_track_id_.empty()) {
          res.toggle_preview_track_id = previewing_track_id_;
          previewing_track_id_.clear();
          res.stop_preview = true;
          res.restore_menu_bgm = true;
        }
        break;
      }
      case Action::kToggleGame:
      case Action::kFocusToolbar:
      case Action::kPagePrev:
      case Action::kPageNext:
      case Action::kCancel:
        break;
    }
    return res;
  }

  // ---- Page 3: PLAYLIST (Game Rail <-> Toolbar [Pool/All/Battle Defaults/None] <-> Track List) ----
  switch (action) {
    case Action::kToggleGame:
      return ToggleCurrentGameEnabled();
    case Action::kFocusToolbar:
      if (playlist_focus_ == PlaylistFocus::kToolbar) {
        playlist_focus_ =
            (ImportedCount(active_game_) > 0) ? PlaylistFocus::kTracks : PlaylistFocus::kGames;
      } else {
        playlist_focus_ = PlaylistFocus::kToolbar;
        if (ImportedCount(active_game_) == 0) {
          toolbar_item_ = ToolbarItem::kPoolToggle;
        } else if (toolbar_item_ == ToolbarItem::kPoolToggle) {
          toolbar_item_ = ToolbarItem::kAll;
        }
      }
      break;
    case Action::kUp:
      if (playlist_focus_ == PlaylistFocus::kGames) {
        const int cur = static_cast<int>(active_game_);
        active_game_ = static_cast<Game>((cur + kGameCount - 1) % kGameCount);
        ClampCursor(active_game_);
      } else if (playlist_focus_ == PlaylistFocus::kTracks) {
        const size_t gi = static_cast<size_t>(active_game_);
        if (track_cursor_[gi] > 0) {
          --track_cursor_[gi];
        } else {
          // Seamless controller access: stepping Up from Track 0 lands directly on the toolbar.
          playlist_focus_ = PlaylistFocus::kToolbar;
          if (toolbar_item_ == ToolbarItem::kPoolToggle && ImportedCount(active_game_) > 0) {
            toolbar_item_ = ToolbarItem::kAll;
          }
        }
      }
      break;
    case Action::kDown:
      if (playlist_focus_ == PlaylistFocus::kGames) {
        const int cur = static_cast<int>(active_game_);
        active_game_ = static_cast<Game>((cur + 1) % kGameCount);
        ClampCursor(active_game_);
      } else if (playlist_focus_ == PlaylistFocus::kToolbar) {
        if (ImportedCount(active_game_) > 0) {
          playlist_focus_ = PlaylistFocus::kTracks;
        }
      } else {
        const size_t gi = static_cast<size_t>(active_game_);
        const int max_idx = static_cast<int>(tracks_by_game_[gi].size()) - 1;
        if (track_cursor_[gi] < max_idx) ++track_cursor_[gi];
      }
      break;
    case Action::kLeft:
      if (playlist_focus_ == PlaylistFocus::kTracks) {
        playlist_focus_ = PlaylistFocus::kGames;
      } else if (playlist_focus_ == PlaylistFocus::kToolbar) {
        const int cur = static_cast<int>(toolbar_item_);
        if (cur > 0) {
          toolbar_item_ = static_cast<ToolbarItem>(cur - 1);
        } else {
          playlist_focus_ = PlaylistFocus::kGames;
        }
      }
      break;
    case Action::kRight:
      if (playlist_focus_ == PlaylistFocus::kGames) {
        if (ImportedCount(active_game_) > 0) {
          playlist_focus_ = PlaylistFocus::kTracks;
        } else {
          playlist_focus_ = PlaylistFocus::kToolbar;
          toolbar_item_ = ToolbarItem::kPoolToggle;
        }
      } else if (playlist_focus_ == PlaylistFocus::kToolbar) {
        const int max_tb = (ImportedCount(active_game_) > 0) ? (kToolbarCount - 1) : 0;
        const int cur = static_cast<int>(toolbar_item_);
        if (cur < max_tb) {
          toolbar_item_ = static_cast<ToolbarItem>(cur + 1);
        }
      }
      break;
    case Action::kConfirm:
      if (playlist_focus_ == PlaylistFocus::kGames) {
        return ToggleCurrentGameEnabled();
      }
      if (playlist_focus_ == PlaylistFocus::kToolbar) {
        switch (toolbar_item_) {
          case ToolbarItem::kPoolToggle: return ToggleCurrentGameEnabled();
          case ToolbarItem::kAll: return ApplyBatch(Batch::kAll);
          case ToolbarItem::kBattleDefaults: return ApplyBatch(Batch::kBattleDefaults);
          case ToolbarItem::kNone: return ApplyBatch(Batch::kNone);
          case ToolbarItem::kCount: break;
        }
        break;
      }
      if (ImportedCount(active_game_) == 0) break;
      {
        const size_t gi = static_cast<size_t>(active_game_);
        const auto& list = tracks_by_game_[gi];
        const int idx = track_cursor_[gi];
        if (idx < 0 || idx >= static_cast<int>(list.size())) break;
        const TrackInfo& track = list[static_cast<size_t>(idx)];
        if (!track.available) break;
        const bool next_on = !jukebox::IsTrackEnabled(config_, track);
        jukebox::SetTrackEnabled(config_, track, next_on);
        res.config_changed = true;
      }
      break;
    case Action::kPreview:
      if (playlist_focus_ != PlaylistFocus::kTracks || ImportedCount(active_game_) == 0) {
        if (!previewing_track_id_.empty()) {
          res.toggle_preview_track_id = previewing_track_id_;
          previewing_track_id_.clear();
          res.stop_preview = true;
          res.restore_menu_bgm = true;
        }
        break;
      }
      {
        const size_t gi = static_cast<size_t>(active_game_);
        const auto& list = tracks_by_game_[gi];
        const int idx = track_cursor_[gi];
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
      }
      break;
    case Action::kPagePrev:
    case Action::kPageNext:
    case Action::kCancel:
      break;
  }
  return res;
}

StepResult UiState::ApplyBatch(Batch batch) {
  StepResult res;
  if (closed_ || ImportedCount(active_game_) == 0) return res;
  reset_armed_ = false;

  const size_t gi = static_cast<size_t>(active_game_);
  const auto& tracks = tracks_by_game_[gi];
  if (tracks.empty()) return res;

  bool pool_changed = false;
  if ((batch == Batch::kAll || batch == Batch::kBattleDefaults) && !config_.enabled_games[gi]) {
    jukebox::SetGameEnabled(config_, active_game_, true);
    pool_changed = true;
  }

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

  if (pool_changed || next_disabled != config_.disabled_tracks ||
      next_override != config_.enabled_tracks_override) {
    config_.disabled_tracks = std::move(next_disabled);
    config_.enabled_tracks_override = std::move(next_override);
    config_.preset = Preset::kCustom;
    res.config_changed = true;
  }
  res.batch_applied = batch;
  return res;
}

StepResult UiState::ClickModeRow(int row, int cycle_dir) {
  if (row < 0 || row >= kModeRowCount) return {};
  picker_target_ = PickerTarget::kNone;
  page_ = Page::kModes;
  SetModeRow(row);
  if (cycle_dir < 0) return HandleAction(Action::kLeft);
  if (cycle_dir > 0) return HandleAction(Action::kRight);
  return HandleAction(Action::kConfirm);
}

StepResult UiState::ClickScreenRow(int row, int cycle_dir) {
  if (row < 0 || row >= kScreenRowCount) return {};
  picker_target_ = PickerTarget::kNone;
  page_ = Page::kScreens;
  SetScreenRow(row);
  if (cycle_dir < 0) return HandleAction(Action::kLeft);
  if (cycle_dir > 0) return HandleAction(Action::kRight);
  return HandleAction(Action::kConfirm);
}

StepResult UiState::ClickGameRail(Game game) {
  if (game >= Game::kCount) return {};
  reset_armed_ = false;
  const bool same = (active_game_ == game);
  active_game_ = game;
  ClampCursor(game);
  if (picker_target_ != PickerTarget::kNone) {
    playlist_focus_ =
        (ImportedCount(game) > 0) ? PlaylistFocus::kTracks : PlaylistFocus::kGames;
    return {};
  }
  page_ = Page::kPlaylist;
  playlist_focus_ = PlaylistFocus::kGames;
  if (same) {
    return ToggleCurrentGameEnabled();
  }
  return {};
}

StepResult UiState::ClickToolbar(ToolbarItem item) {
  if (picker_target_ != PickerTarget::kNone || item >= ToolbarItem::kCount) return {};
  page_ = Page::kPlaylist;
  playlist_focus_ = PlaylistFocus::kToolbar;
  toolbar_item_ = item;
  return HandleAction(Action::kConfirm);
}

StepResult UiState::ClickTrack(int index, bool right_click_preview) {
  const auto& list = tracks_by_game_[static_cast<size_t>(active_game_)];
  if (index < 0 || index >= static_cast<int>(list.size())) return {};
  reset_armed_ = false;
  if (picker_target_ == PickerTarget::kNone) {
    page_ = Page::kPlaylist;
  }
  playlist_focus_ = PlaylistFocus::kTracks;
  track_cursor_[static_cast<size_t>(active_game_)] = index;
  return HandleAction(right_click_preview ? Action::kPreview : Action::kConfirm);
}

StepResult UiState::ToggleCurrentGameEnabled() {
  StepResult res;
  if (closed_) return res;
  reset_armed_ = false;
  const size_t gi = static_cast<size_t>(active_game_);
  const bool next_on = !config_.enabled_games[gi];
  jukebox::SetGameEnabled(config_, active_game_, next_on);
  res.config_changed = true;
  return res;
}

void UiState::SelectPage(Page page) {
  if (page >= Page::kCount) return;
  if (picker_target_ != PickerTarget::kNone) {
    picker_target_ = PickerTarget::kNone;
  }
  reset_armed_ = false;
  page_ = page;
  if (page_ == Page::kPlaylist) {
    if (ImportedCount(active_game_) == 0) {
      playlist_focus_ = PlaylistFocus::kGames;
    } else if (playlist_focus_ == PlaylistFocus::kToolbar &&
               toolbar_item_ == ToolbarItem::kPoolToggle) {
      toolbar_item_ = ToolbarItem::kAll;
    }
  }
}

void UiState::SelectGame(Game game) {
  if (game >= Game::kCount) return;
  reset_armed_ = false;
  active_game_ = game;
  ClampCursor(game);
  if (ImportedCount(game) == 0 && playlist_focus_ == PlaylistFocus::kTracks) {
    playlist_focus_ = PlaylistFocus::kGames;
  }
}

void UiState::SetModeRow(int row) {
  if (row < 0 || row >= kModeRowCount) return;
  if (mode_row_ != row) reset_armed_ = false;
  mode_row_ = row;
}

void UiState::SetScreenRow(int row) {
  if (row < 0 || row >= kScreenRowCount) return;
  reset_armed_ = false;
  screen_row_ = row;
}

void UiState::SetPlaylistFocus(PlaylistFocus focus) {
  if (picker_target_ != PickerTarget::kNone && focus == PlaylistFocus::kToolbar) return;
  reset_armed_ = false;
  playlist_focus_ = focus;
}

void UiState::SetToolbarItem(ToolbarItem item) {
  if (item >= ToolbarItem::kCount) return;
  reset_armed_ = false;
  toolbar_item_ = item;
}

void UiState::SetTrackCursor(int index) {
  const size_t gi = static_cast<size_t>(active_game_);
  if (tracks_by_game_[gi].empty()) {
    track_cursor_[gi] = 0;
    return;
  }
  const int next = std::clamp(index, 0, static_cast<int>(tracks_by_game_[gi].size()) - 1);
  if (track_cursor_[gi] != next) reset_armed_ = false;
  track_cursor_[gi] = next;
}

void UiState::SyncPreviewTrack(std::string_view track_id) {
  previewing_track_id_ = std::string(track_id);
}

int UiState::track_cursor(Game game) const noexcept {
  const size_t gi = static_cast<size_t>(game);
  return (gi < track_cursor_.size()) ? track_cursor_[gi] : 0;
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

const TrackInfo* UiState::FindTrack(std::string_view track_id) const noexcept {
  if (track_id.empty()) return nullptr;
  for (const auto& bucket : tracks_by_game_) {
    for (const auto& t : bucket) {
      if (t.id == track_id) return &t;
    }
  }
  return nullptr;
}

std::string UiState::FindTrackTitle(std::string_view track_id) const {
  if (const TrackInfo* t = FindTrack(track_id)) return t->title;
  return std::string(track_id);
}

}  // namespace doa4::jukebox_ui
