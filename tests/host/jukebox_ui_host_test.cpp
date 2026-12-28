#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "../../src/doa4_jukebox_catalog.h"
#include "../../src/doa4_jukebox_config.h"
#include "../../src/doa4_jukebox_ui_state.h"

namespace {

int g_checks = 0;
int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
  ++g_checks;
  if (!cond) {
    ++g_failures;
    std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
  }
}

#define CHECK(x) Check((x), #x, __LINE__)

using namespace doa4::jukebox;
using namespace doa4::jukebox_ui;

TrackInfo MakeTrack(Game game, const char* id, const char* title, bool default_in_pool,
                    bool available, const char* category = "Battle") {
  TrackInfo t;
  t.id = id;
  t.title = title;
  t.subtitle = "Test Artist";
  t.category = category;
  t.game = game;
  t.format = (game == Game::kDoa4) ? AudioFormat::kDoa4Xwb : AudioFormat::kAdx;
  t.default_in_pool = default_in_pool;
  t.available = available;
  return t;
}

std::vector<TrackInfo> SampleTracks(bool include_doa2u = true, bool include_doa3 = true,
                                    bool include_doax2 = false) {
  std::vector<TrackInfo> tracks;
  tracks.push_back(MakeTrack(Game::kDoa4, "doa4:bgm_kas", "Blazed Up Melpomene", true, true));
  tracks.push_back(MakeTrack(Game::kDoa4, "doa4:bgm_aya", "Tehu Tehu", true, true));
  tracks.push_back(
      MakeTrack(Game::kDoa4, "doa4:bgm_select", "Select Theme", false, true, "Menu"));
  tracks.push_back(
      MakeTrack(Game::kDoa2u, "doa2u:bgm_ks", "DOA2U Kasumi", true, include_doa2u));
  tracks.push_back(
      MakeTrack(Game::kDoa2u, "doa2u:bgm_sel", "DOA2U Select", false, include_doa2u, "Menu"));
  tracks.push_back(
      MakeTrack(Game::kDoa3, "doa3:bgm_ryu", "DOA3 Ryu", true, include_doa3));
  tracks.push_back(
      MakeTrack(Game::kDoaX2, "doax2:song_01", "DOAX2 Song", true, include_doax2));
  return tracks;
}

void TestPaneAndTabNavigation() {
  UiState st;
  st.Init(DefaultConfig(), SampleTracks());

  CHECK(st.pane() == Pane::kLeft);
  CHECK(st.active_tab() == Game::kDoa4);
  CHECK(st.left_row() == static_cast<int>(LeftRow::kPreset));

  // Tab / LT / RT switches Left <-> Right.
  st.HandleAction(Action::kSwitchPane);
  CHECK(st.pane() == Pane::kRight);
  st.HandleAction(Action::kSwitchPane);
  CHECK(st.pane() == Pane::kLeft);

  // Left from Right Pane returns to Left Pane.
  st.HandleAction(Action::kSwitchPane);
  CHECK(st.pane() == Pane::kRight);
  st.HandleAction(Action::kLeft);
  CHECK(st.pane() == Pane::kLeft);

  // Right on non-cycling Reset row jumps to Right Pane.
  st.SetLeftRow(static_cast<int>(LeftRow::kReset));
  st.HandleAction(Action::kRight);
  CHECK(st.pane() == Pane::kRight);

  // LB / RB cycles DOA4 -> DOA2U -> DOA3 -> DOAX2 -> DOA4 and backwards.
  st.HandleAction(Action::kTabNext);
  CHECK(st.active_tab() == Game::kDoa2u);
  st.HandleAction(Action::kTabNext);
  CHECK(st.active_tab() == Game::kDoa3);
  st.HandleAction(Action::kTabNext);
  CHECK(st.active_tab() == Game::kDoaX2);
  st.HandleAction(Action::kTabNext);
  CHECK(st.active_tab() == Game::kDoa4);
  st.HandleAction(Action::kTabPrev);
  CHECK(st.active_tab() == Game::kDoaX2);
  st.HandleAction(Action::kTabPrev);
  CHECK(st.active_tab() == Game::kDoa3);

  // Y toggles whole current game in pool and switches Preset to Custom.
  CHECK(!st.config().enabled_games[static_cast<size_t>(Game::kDoa3)]);
  const StepResult r_on = st.HandleAction(Action::kToggleGame);
  CHECK(r_on.config_changed);
  CHECK(st.config().enabled_games[static_cast<size_t>(Game::kDoa3)]);
  CHECK(st.config().preset == Preset::kCustom);
  const StepResult r_off = st.HandleAction(Action::kToggleGame);
  CHECK(r_off.config_changed);
  CHECK(!st.config().enabled_games[static_cast<size_t>(Game::kDoa3)]);
}

void TestPresetCyclingAndTrackToggle() {
  UiState st;
  st.Init(DefaultConfig(), SampleTracks());
  CHECK(st.config().preset == Preset::kRetailDefault);
  CHECK(st.config().versus_mode == VersusMode::kRetail);

  // Cycling Preset forward from Retail Default -> DOA4 enables playlist mode.
  const StepResult r1 = st.HandleAction(Action::kRight);
  CHECK(r1.config_changed);
  CHECK(st.config().preset == Preset::kDoa4);
  CHECK(st.config().versus_mode == VersusMode::kPlaylist);
  CHECK(st.config().enabled_games[0]);
  CHECK(!st.config().enabled_games[1]);
  CHECK(st.ActiveCount(Game::kDoa4) == 2);
  CHECK(st.ImportedCount(Game::kDoa4) == 3);

  // Cycle to DOA2U.
  st.HandleAction(Action::kRight);
  CHECK(st.config().preset == Preset::kDoa2u);
  CHECK(!st.config().enabled_games[0]);
  CHECK(st.config().enabled_games[1]);
  CHECK(st.ActiveCount(Game::kDoa2u) == 1);

  // Cycle back to DOA4 and toggle first track OFF -> switches preset to Custom.
  st.HandleAction(Action::kLeft);
  CHECK(st.config().preset == Preset::kDoa4);
  st.HandleAction(Action::kSwitchPane);
  CHECK(st.pane() == Pane::kRight);
  const StepResult r_toggle = st.HandleAction(Action::kConfirm);
  CHECK(r_toggle.config_changed);
  CHECK(st.config().preset == Preset::kCustom);
  CHECK(st.ActiveCount(Game::kDoa4) == 1);

  // Batch actions: All -> Battle Defaults -> None.
  const StepResult r_all = st.ApplyBatch(Batch::kAll);
  CHECK(r_all.config_changed);
  CHECK(st.ActiveCount(Game::kDoa4) == 3);

  const StepResult r_def = st.ApplyBatch(Batch::kBattleDefaults);
  CHECK(r_def.config_changed);
  CHECK(st.ActiveCount(Game::kDoa4) == 2);

  const StepResult r_none = st.ApplyBatch(Batch::kNone);
  CHECK(r_none.config_changed);
  CHECK(st.ActiveCount(Game::kDoa4) == 0);
}

void TestLeftPaneModeControls() {
  UiState st;
  st.Init(DefaultConfig(), SampleTracks());

  // Play Order
  st.HandleAction(Action::kDown);
  CHECK(st.left_row() == static_cast<int>(LeftRow::kPlayOrder));
  CHECK(st.config().play_order == PlayOrder::kInOrder);
  st.HandleAction(Action::kRight);
  CHECK(st.config().play_order == PlayOrder::kShuffle);

  // Fight BGM
  st.HandleAction(Action::kDown);
  CHECK(st.left_row() == static_cast<int>(LeftRow::kFightBgm));
  CHECK(st.config().versus_mode == VersusMode::kRetail);
  st.HandleAction(Action::kConfirm);
  CHECK(st.config().versus_mode == VersusMode::kPlaylist);

  // Crash Club
  st.HandleAction(Action::kDown);
  CHECK(st.left_row() == static_cast<int>(LeftRow::kKeepCrashClub));
  CHECK(st.config().keep_crash_club);
  st.HandleAction(Action::kLeft);
  CHECK(!st.config().keep_crash_club);

  // Nassau Station (Halo)
  st.HandleAction(Action::kDown);
  CHECK(st.left_row() == static_cast<int>(LeftRow::kKeepHaloStage));
  CHECK(st.config().keep_halo_stage);
  st.HandleAction(Action::kRight);
  CHECK(!st.config().keep_halo_stage);

  // Story / Time Attack BGM
  st.HandleAction(Action::kDown);
  CHECK(st.left_row() == static_cast<int>(LeftRow::kStoryBgm));
  CHECK(st.config().story_time_attack_mode == StoryMode::kRetail);
  st.HandleAction(Action::kConfirm);
  CHECK(st.config().story_time_attack_mode == StoryMode::kPlaylist);
}

void TestTrackPickerAssignAndCancel() {
  UiState st;
  st.Init(DefaultConfig(), SampleTracks());

  // Main Menu picker: A assigns highlighted track and returns to Left Pane.
  st.SetPane(Pane::kLeft);
  st.SetLeftRow(static_cast<int>(LeftRow::kMainMenu));
  st.HandleAction(Action::kConfirm);
  CHECK(st.picker_target() == PickerTarget::kMainMenu);
  CHECK(st.pane() == Pane::kRight);

  // Switching pane while picking stays in Right Pane.
  st.HandleAction(Action::kSwitchPane);
  CHECK(st.pane() == Pane::kRight);

  // Move to track 1 ("Tehu Tehu") and assign.
  st.HandleAction(Action::kDown);
  const StepResult r_assign = st.HandleAction(Action::kConfirm);
  CHECK(r_assign.picker_assigned);
  CHECK(r_assign.config_changed);
  CHECK(!r_assign.close);
  CHECK(st.picker_target() == PickerTarget::kNone);
  CHECK(st.pane() == Pane::kLeft);
  CHECK(st.config().menu_slot.mode == SlotMode::kPinned);
  CHECK(st.config().menu_slot.track_id == "doa4:bgm_aya");

  // DOA Online picker: A assigns highlighted track and returns to Left Pane.
  st.SetLeftRow(static_cast<int>(LeftRow::kOnlineMenu));
  CHECK(st.config().online_slot.mode == SlotMode::kDefault);
  st.HandleAction(Action::kConfirm);
  CHECK(st.picker_target() == PickerTarget::kOnlineMenu);
  CHECK(st.pane() == Pane::kRight);
  const StepResult r_online_assign = st.HandleAction(Action::kConfirm);
  CHECK(r_online_assign.picker_assigned);
  CHECK(r_online_assign.config_changed);
  CHECK(st.picker_target() == PickerTarget::kNone);
  CHECK(st.pane() == Pane::kLeft);
  CHECK(st.config().online_slot.mode == SlotMode::kPinned);
  CHECK(st.config().online_slot.track_id == "doa4:bgm_aya");

  // Sparring picker: B cancels picker WITHOUT closing Jukebox and leaves Sparring unchanged.
  st.SetLeftRow(static_cast<int>(LeftRow::kSparring));
  CHECK(st.config().sparring_slot.mode == SlotMode::kDefault);
  st.HandleAction(Action::kConfirm);
  CHECK(st.picker_target() == PickerTarget::kSparring);
  CHECK(st.pane() == Pane::kRight);
  const StepResult r_cancel = st.HandleAction(Action::kCancel);
  CHECK(r_cancel.picker_cancelled);
  CHECK(!r_cancel.close);
  CHECK(!r_cancel.save_config);
  CHECK(!st.is_closed());
  CHECK(st.picker_target() == PickerTarget::kNone);
  CHECK(st.pane() == Pane::kLeft);
  CHECK(st.config().sparring_slot.mode == SlotMode::kDefault);

  // Cycling slot mode via Left/Right works cleanly (Default -> Playlist -> Pinned -> Default).
  st.HandleAction(Action::kRight);
  CHECK(st.config().sparring_slot.mode == SlotMode::kPlaylist);
  st.HandleAction(Action::kRight);
  CHECK(st.config().sparring_slot.mode == SlotMode::kPinned);
  st.HandleAction(Action::kRight);
  CHECK(st.config().sparring_slot.mode == SlotMode::kDefault);
}

void TestResetTwoPressArmDisarmAndConfirm() {
  Config cfg = DefaultConfig();
  ApplyPreset(cfg, Preset::kAllGames);
  cfg.play_order = PlayOrder::kShuffle;
  cfg.keep_crash_club = false;
  cfg.menu_slot.mode = SlotMode::kPinned;
  cfg.menu_slot.track_id = "doa4:bgm_aya";

  UiState st;
  st.Init(cfg, SampleTracks());
  st.SetLeftRow(static_cast<int>(LeftRow::kReset));

  // First press arms confirmation without resetting.
  const StepResult r_arm = st.HandleAction(Action::kConfirm);
  CHECK(!r_arm.reset_triggered);
  CHECK(!r_arm.config_changed);
  CHECK(st.reset_armed());
  CHECK(st.config().play_order == PlayOrder::kShuffle);

  // Pressing B disarms without closing Jukebox.
  const StepResult r_disarm_b = st.HandleAction(Action::kCancel);
  CHECK(!r_disarm_b.close);
  CHECK(!st.reset_armed());
  CHECK(!st.is_closed());

  // Moving cursor disarms.
  st.HandleAction(Action::kConfirm);
  CHECK(st.reset_armed());
  st.HandleAction(Action::kUp);
  CHECK(!st.reset_armed());

  // Two consecutive presses reset every field to DefaultConfig().
  st.SetLeftRow(static_cast<int>(LeftRow::kReset));
  st.HandleAction(Action::kConfirm);
  CHECK(st.reset_armed());
  const StepResult r_confirm = st.HandleAction(Action::kConfirm);
  CHECK(r_confirm.reset_triggered);
  CHECK(r_confirm.config_changed);
  CHECK(!st.reset_armed());
  CHECK(st.config().preset == Preset::kRetailDefault);
  CHECK(st.config().versus_mode == VersusMode::kRetail);
  CHECK(st.config().play_order == PlayOrder::kInOrder);
  CHECK(st.config().keep_crash_club);
  CHECK(st.config().keep_halo_stage);
  CHECK(st.config().story_time_attack_mode == StoryMode::kRetail);
  CHECK(st.config().menu_slot.mode == SlotMode::kDefault);
  CHECK(st.config().menu_slot.track_id.empty());
  CHECK(st.config().enabled_games[0]);
  CHECK(!st.config().enabled_games[1]);
}

void TestPreviewAndUnimportedTab() {
  UiState st;
  st.Init(DefaultConfig(), SampleTracks(true, true, false));
  st.SetPane(Pane::kRight);

  // Preview start & toggle stop on same track.
  const StepResult r_start = st.HandleAction(Action::kPreview);
  CHECK(r_start.toggle_preview_track_id.has_value());
  CHECK(*r_start.toggle_preview_track_id == "doa4:bgm_kas");
  CHECK(!r_start.stop_preview);
  CHECK(st.previewing_track_id() == "doa4:bgm_kas");

  const StepResult r_stop = st.HandleAction(Action::kPreview);
  CHECK(r_stop.toggle_preview_track_id.has_value());
  CHECK(r_stop.stop_preview);
  CHECK(r_stop.restore_menu_bgm);
  CHECK(st.previewing_track_id().empty());

  // Preview can be stopped from Left Pane or an unimported tab, and stays a no-op when idle.
  const StepResult r_start2 = st.HandleAction(Action::kPreview);
  CHECK(r_start2.toggle_preview_track_id.has_value());
  CHECK(st.previewing_track_id() == "doa4:bgm_kas");
  st.SetPane(Pane::kLeft);
  const StepResult r_stop_left = st.HandleAction(Action::kPreview);
  CHECK(r_stop_left.toggle_preview_track_id.has_value());
  CHECK(*r_stop_left.toggle_preview_track_id == "doa4:bgm_kas");
  CHECK(r_stop_left.stop_preview);
  CHECK(r_stop_left.restore_menu_bgm);
  CHECK(st.previewing_track_id().empty());
  const StepResult r_noop_left = st.HandleAction(Action::kPreview);
  CHECK(!r_noop_left.toggle_preview_track_id.has_value());

  st.SetPane(Pane::kRight);
  const StepResult r_start3 = st.HandleAction(Action::kPreview);
  CHECK(r_start3.toggle_preview_track_id.has_value());
  st.SelectTab(Game::kDoaX2);
  CHECK(st.ImportedCount(Game::kDoaX2) == 0);
  const StepResult r_stop_empty = st.HandleAction(Action::kPreview);
  CHECK(r_stop_empty.stop_preview);
  CHECK(r_stop_empty.restore_menu_bgm);
  CHECK(st.previewing_track_id().empty());

  // Unimported DOAX2 tab ignores checkbox toggle, preview, and picker assign.
  CHECK(st.ImportedCount(Game::kDoaX2) == 0);
  const StepResult r_tog = st.HandleAction(Action::kConfirm);
  CHECK(!r_tog.config_changed);
  const StepResult r_prev = st.HandleAction(Action::kPreview);
  CHECK(!r_prev.toggle_preview_track_id.has_value());

  st.SetPane(Pane::kLeft);
  st.SetLeftRow(static_cast<int>(LeftRow::kMainMenu));
  st.HandleAction(Action::kConfirm);
  CHECK(st.picker_target() == PickerTarget::kMainMenu);
  st.SelectTab(Game::kDoaX2);
  const StepResult r_assign = st.HandleAction(Action::kConfirm);
  CHECK(!r_assign.picker_assigned);
  CHECK(st.picker_target() == PickerTarget::kMainMenu);
}

void TestRootCancelCloseAndReleaseGuard() {
  UiState st;
  st.Init(DefaultConfig(), SampleTracks());
  CHECK(!st.is_closed());

  const StepResult r = st.HandleAction(Action::kCancel);
  CHECK(r.close);
  CHECK(r.save_config);
  CHECK(r.stop_preview);
  CHECK(r.restore_menu_bgm);
  CHECK(!r.menu_config_changed);
  CHECK(r.arm_release_guard);
  CHECK(st.is_closed());

  // Changing menu_slot flags menu_config_changed on close without prior preview.
  UiState st_menu;
  st_menu.Init(DefaultConfig(), SampleTracks());
  st_menu.SetLeftRow(static_cast<int>(LeftRow::kMainMenu));
  st_menu.HandleAction(Action::kRight);  // Default -> Playlist
  const StepResult r_menu = st_menu.HandleAction(Action::kCancel);
  CHECK(r_menu.close);
  CHECK(r_menu.menu_config_changed);

  // Changing pool while menu_slot is Playlist also flags menu_config_changed on close.
  Config playlist_cfg = DefaultConfig();
  playlist_cfg.menu_slot.mode = SlotMode::kPlaylist;
  UiState st_pool;
  st_pool.Init(playlist_cfg, SampleTracks());
  st_pool.HandleAction(Action::kToggleGame);
  const StepResult r_pool = st_pool.HandleAction(Action::kCancel);
  CHECK(r_pool.close);
  CHECK(r_pool.menu_config_changed);

  // Changing pool while menu_slot is Default does NOT flag menu_config_changed.
  UiState st_non_menu;
  st_non_menu.Init(DefaultConfig(), SampleTracks());
  st_non_menu.HandleAction(Action::kToggleGame);
  const StepResult r_non_menu = st_non_menu.HandleAction(Action::kCancel);
  CHECK(r_non_menu.close);
  CHECK(!r_non_menu.menu_config_changed);
}

void TestMouseClickHelpers() {
  UiState st;
  st.Init(DefaultConfig(), SampleTracks());

  const StepResult r_left = st.ClickLeftRow(static_cast<int>(LeftRow::kKeepCrashClub), 0);
  CHECK(r_left.config_changed);
  CHECK(!st.config().keep_crash_club);

  const StepResult r_cyc = st.ClickLeftRow(static_cast<int>(LeftRow::kPreset), 1);
  CHECK(r_cyc.config_changed);
  CHECK(st.config().preset == Preset::kDoa4);

  const StepResult r_track = st.ClickRightTrack(1, /*right_click_preview=*/false);
  CHECK(r_track.config_changed);
  CHECK(st.config().preset == Preset::kCustom);
  CHECK(st.ActiveCount(Game::kDoa4) == 1);

  const StepResult r_rclick = st.ClickRightTrack(0, /*right_click_preview=*/true);
  CHECK(r_rclick.toggle_preview_track_id.has_value());
  CHECK(*r_rclick.toggle_preview_track_id == "doa4:bgm_kas");
}

}  // namespace

int main() {
  TestPaneAndTabNavigation();
  TestPresetCyclingAndTrackToggle();
  TestLeftPaneModeControls();
  TestTrackPickerAssignAndCancel();
  TestResetTwoPressArmDisarmAndConfirm();
  TestPreviewAndUnimportedTab();
  TestRootCancelCloseAndReleaseGuard();
  TestMouseClickHelpers();

  if (g_failures == 0) {
    std::printf("PASSED: %d checks, 0 failures\n", g_checks);
    return 0;
  }
  std::printf("FAILED: %d checks, %d failures\n", g_checks, g_failures);
  return 1;
}
