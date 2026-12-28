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

void TestPageSwitchingAndModeControls() {
  UiState st;
  st.Init(DefaultConfig(), SampleTracks());

  CHECK(st.page() == Page::kModes);
  CHECK(st.mode_row() == static_cast<int>(ModeRow::kPreset));
  CHECK(st.active_game() == Game::kDoa4);

  // LB / RB cycles MODES -> SCREENS -> PLAYLIST -> MODES and backwards.
  st.HandleAction(Action::kPageNext);
  CHECK(st.page() == Page::kScreens);
  st.HandleAction(Action::kPageNext);
  CHECK(st.page() == Page::kPlaylist);
  st.HandleAction(Action::kPageNext);
  CHECK(st.page() == Page::kModes);
  st.HandleAction(Action::kPagePrev);
  CHECK(st.page() == Page::kPlaylist);
  st.HandleAction(Action::kPagePrev);
  CHECK(st.page() == Page::kScreens);
  st.HandleAction(Action::kPagePrev);
  CHECK(st.page() == Page::kModes);

  // Preset cycling
  CHECK(st.config().preset == Preset::kRetailDefault);
  const StepResult r_p = st.HandleAction(Action::kRight);
  CHECK(r_p.config_changed);
  CHECK(st.config().preset == Preset::kDoa4);
  CHECK(st.config().versus_mode == VersusMode::kPlaylist);

  // Play Order
  st.HandleAction(Action::kDown);
  CHECK(st.mode_row() == static_cast<int>(ModeRow::kPlayOrder));
  CHECK(st.config().play_order == PlayOrder::kInOrder);
  st.HandleAction(Action::kRight);
  CHECK(st.config().play_order == PlayOrder::kShuffle);

  // Versus & Online BGM
  st.HandleAction(Action::kDown);
  CHECK(st.mode_row() == static_cast<int>(ModeRow::kFightBgm));
  st.HandleAction(Action::kConfirm);
  CHECK(st.config().versus_mode == VersusMode::kRetail);
  st.HandleAction(Action::kConfirm);
  CHECK(st.config().versus_mode == VersusMode::kPlaylist);

  // Story & Time Attack BGM
  st.HandleAction(Action::kDown);
  CHECK(st.mode_row() == static_cast<int>(ModeRow::kStoryBgm));
  CHECK(st.config().story_time_attack_mode == StoryMode::kRetail);
  st.HandleAction(Action::kConfirm);
  CHECK(st.config().story_time_attack_mode == StoryMode::kPlaylist);

  // Crash Club
  st.HandleAction(Action::kDown);
  CHECK(st.mode_row() == static_cast<int>(ModeRow::kKeepCrashClub));
  CHECK(st.config().keep_crash_club);
  st.HandleAction(Action::kLeft);
  CHECK(!st.config().keep_crash_club);

  // Nassau Station (Halo)
  st.HandleAction(Action::kDown);
  CHECK(st.mode_row() == static_cast<int>(ModeRow::kKeepHaloStage));
  CHECK(st.config().keep_halo_stage);
  st.HandleAction(Action::kRight);
  CHECK(!st.config().keep_halo_stage);
}

void TestControllerNavigablePlaylistToolbarAndGames() {
  UiState st;
  st.Init(DefaultConfig(), SampleTracks());
  st.SelectPage(Page::kPlaylist);

  // Enters PLAYLIST focused on DOA4 track list (row 0).
  CHECK(st.playlist_focus() == PlaylistFocus::kTracks);
  CHECK(st.active_game() == Game::kDoa4);
  CHECK(st.track_cursor() == 0);
  CHECK(st.ActiveCount(Game::kDoa4) == 2);

  // Pressing Up from Track 0 moves seamlessly onto the controller Toolbar (All).
  st.HandleAction(Action::kUp);
  CHECK(st.playlist_focus() == PlaylistFocus::kToolbar);
  CHECK(st.toolbar_item() == ToolbarItem::kAll);

  // Confirm on "All" enables all 3 DOA4 tracks (including non-battle Menu track).
  const StepResult r_all = st.HandleAction(Action::kConfirm);
  CHECK(r_all.config_changed);
  CHECK(r_all.batch_applied == Batch::kAll);
  CHECK(st.ActiveCount(Game::kDoa4) == 3);

  // Right -> Battle Defaults -> Confirm restores the 2 battle defaults.
  st.HandleAction(Action::kRight);
  CHECK(st.toolbar_item() == ToolbarItem::kBattleDefaults);
  const StepResult r_def = st.HandleAction(Action::kConfirm);
  CHECK(r_def.config_changed);
  CHECK(r_def.batch_applied == Batch::kBattleDefaults);
  CHECK(st.ActiveCount(Game::kDoa4) == 2);

  // Right -> None -> Confirm clears all DOA4 tracks.
  st.HandleAction(Action::kRight);
  CHECK(st.toolbar_item() == ToolbarItem::kNone);
  const StepResult r_none = st.HandleAction(Action::kConfirm);
  CHECK(r_none.config_changed);
  CHECK(r_none.batch_applied == Batch::kNone);
  CHECK(st.ActiveCount(Game::kDoa4) == 0);

  // Down from toolbar drops back into tracks; LT jumps straight back to toolbar from deep row.
  st.HandleAction(Action::kDown);
  CHECK(st.playlist_focus() == PlaylistFocus::kTracks);
  st.HandleAction(Action::kDown);
  st.HandleAction(Action::kDown);
  CHECK(st.track_cursor() == 2);
  st.HandleAction(Action::kFocusToolbar);
  CHECK(st.playlist_focus() == PlaylistFocus::kToolbar);
  st.HandleAction(Action::kFocusToolbar);
  CHECK(st.playlist_focus() == PlaylistFocus::kTracks);

  // Left from Track List moves to Left Game Rail; Down switches to DOA2U.
  st.HandleAction(Action::kLeft);
  CHECK(st.playlist_focus() == PlaylistFocus::kGames);
  st.HandleAction(Action::kDown);
  CHECK(st.active_game() == Game::kDoa2u);
  CHECK(!st.config().enabled_games[static_cast<size_t>(Game::kDoa2u)]);

  // Jumping to Toolbar on excluded DOA2U and hitting "All" auto-enables DOA2U in pool!
  st.HandleAction(Action::kFocusToolbar);
  CHECK(st.playlist_focus() == PlaylistFocus::kToolbar);
  st.SetToolbarItem(ToolbarItem::kAll);
  const StepResult r_d2_all = st.HandleAction(Action::kConfirm);
  CHECK(r_d2_all.config_changed);
  CHECK(st.config().enabled_games[static_cast<size_t>(Game::kDoa2u)]);
  CHECK(st.ActiveCount(Game::kDoa2u) == 2);

  // Walking Left past Pool Toggle returns cleanly to Game Rail.
  st.HandleAction(Action::kLeft);
  CHECK(st.toolbar_item() == ToolbarItem::kPoolToggle);
  const StepResult r_pool_off = st.HandleAction(Action::kConfirm);
  CHECK(r_pool_off.config_changed);
  CHECK(!st.config().enabled_games[static_cast<size_t>(Game::kDoa2u)]);
  st.HandleAction(Action::kLeft);
  CHECK(st.playlist_focus() == PlaylistFocus::kGames);

  // Y shortcut still toggles current game pool ON/OFF from anywhere in PLAYLIST.
  const StepResult r_y = st.HandleAction(Action::kToggleGame);
  CHECK(r_y.config_changed);
  CHECK(st.config().enabled_games[static_cast<size_t>(Game::kDoa2u)]);
}

void TestFourScreensAndTrackPicker() {
  UiState st;
  st.Init(DefaultConfig(), SampleTracks());
  st.SelectPage(Page::kScreens);

  // 1. Main Menu: pick DOA4 track 1 ("Tehu Tehu").
  CHECK(st.screen_row() == static_cast<int>(ScreenRow::kMainMenu));
  st.HandleAction(Action::kConfirm);
  CHECK(st.picker_target() == PickerTarget::kMainMenu);
  CHECK(st.playlist_focus() == PlaylistFocus::kTracks);
  st.HandleAction(Action::kDown);
  const StepResult r_main = st.HandleAction(Action::kConfirm);
  CHECK(r_main.picker_assigned);
  CHECK(r_main.config_changed);
  CHECK(!r_main.close);
  CHECK(st.picker_target() == PickerTarget::kNone);
  CHECK(st.page() == Page::kScreens);
  CHECK(st.config().menu_slot.mode == SlotMode::kPinned);
  CHECK(st.config().menu_slot.track_id == "doa4:bgm_aya");

  // 2. Character Select (separate from Main Menu!): pick DOA2U track 0 ("DOA2U Kasumi").
  st.HandleAction(Action::kDown);
  CHECK(st.screen_row() == static_cast<int>(ScreenRow::kCharSelect));
  CHECK(st.config().char_select_slot.mode == SlotMode::kDefault);
  st.HandleAction(Action::kConfirm);
  CHECK(st.picker_target() == PickerTarget::kCharSelect);
  // LB/RB switches game inside Track Picker without leaving Picker.
  st.HandleAction(Action::kPageNext);
  CHECK(st.active_game() == Game::kDoa2u);
  const StepResult r_cs = st.HandleAction(Action::kConfirm);
  CHECK(r_cs.picker_assigned);
  CHECK(st.picker_target() == PickerTarget::kNone);
  CHECK(st.page() == Page::kScreens);
  CHECK(st.config().char_select_slot.mode == SlotMode::kPinned);
  CHECK(st.config().char_select_slot.track_id == "doa2u:bgm_ks");
  // Main Menu remains untouched!
  CHECK(st.config().menu_slot.track_id == "doa4:bgm_aya");

  // Previewing right from SCREENS previews the pinned Character Select track!
  const StepResult r_prev = st.HandleAction(Action::kPreview);
  CHECK(r_prev.toggle_preview_track_id.has_value());
  CHECK(*r_prev.toggle_preview_track_id == "doa2u:bgm_ks");
  CHECK(!r_prev.stop_preview);

  // Re-opening Character Select picker automatically jumps straight to DOA2U track 0.
  st.SelectGame(Game::kDoa4);
  st.HandleAction(Action::kConfirm);
  CHECK(st.picker_target() == PickerTarget::kCharSelect);
  CHECK(st.active_game() == Game::kDoa2u);
  CHECK(st.track_cursor() == 0);
  // Cancel picker returns cleanly to SCREENS without closing Jukebox.
  const StepResult r_cancel = st.HandleAction(Action::kCancel);
  CHECK(r_cancel.picker_cancelled);
  CHECK(!r_cancel.close);
  CHECK(!st.is_closed());
  CHECK(st.picker_target() == PickerTarget::kNone);
  CHECK(st.page() == Page::kScreens);

  // 3. DOA Online: pick DOA3 track 0 independently.
  st.HandleAction(Action::kDown);
  CHECK(st.screen_row() == static_cast<int>(ScreenRow::kOnlineMenu));
  st.HandleAction(Action::kConfirm);
  CHECK(st.picker_target() == PickerTarget::kOnlineMenu);
  st.SelectGame(Game::kDoa3);
  const StepResult r_on = st.HandleAction(Action::kConfirm);
  CHECK(r_on.picker_assigned);
  CHECK(st.config().online_slot.mode == SlotMode::kPinned);
  CHECK(st.config().online_slot.track_id == "doa3:bgm_ryu");

  // 4. Sparring: cycling mode via Left/Right works cleanly (Default -> Playlist -> Pinned -> Default).
  st.HandleAction(Action::kDown);
  CHECK(st.screen_row() == static_cast<int>(ScreenRow::kSparring));
  CHECK(st.config().sparring_slot.mode == SlotMode::kDefault);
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
  cfg.menu_slot = {SlotMode::kPinned, "doa4:bgm_aya"};
  cfg.char_select_slot = {SlotMode::kPinned, "doa2u:bgm_ks"};

  UiState st;
  st.Init(cfg, SampleTracks());
  st.SetModeRow(static_cast<int>(ModeRow::kReset));

  // First press arms confirmation without resetting.
  const StepResult r_arm = st.HandleAction(Action::kConfirm);
  CHECK(!r_arm.reset_triggered);
  CHECK(!r_arm.config_changed);
  CHECK(st.reset_armed());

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
  st.SetModeRow(static_cast<int>(ModeRow::kReset));
  st.HandleAction(Action::kConfirm);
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
  CHECK(st.config().char_select_slot.mode == SlotMode::kDefault);
  CHECK(st.config().online_slot.mode == SlotMode::kDefault);
  CHECK(st.config().sparring_slot.mode == SlotMode::kDefault);
}

void TestPreviewUnimportedAndCloseGuard() {
  UiState st;
  st.Init(DefaultConfig(), SampleTracks(true, true, false));
  st.SelectPage(Page::kPlaylist);

  // Preview start & toggle stop on same track.
  const StepResult r_start = st.HandleAction(Action::kPreview);
  CHECK(r_start.toggle_preview_track_id.has_value());
  CHECK(*r_start.toggle_preview_track_id == "doa4:bgm_kas");
  CHECK(!r_start.stop_preview);

  const StepResult r_stop = st.HandleAction(Action::kPreview);
  CHECK(r_stop.stop_preview);
  CHECK(r_stop.restore_menu_bgm);
  CHECK(st.previewing_track_id().empty());

  // Preview can be stopped from MODES page too.
  st.HandleAction(Action::kPreview);
  st.SelectPage(Page::kModes);
  const StepResult r_stop_modes = st.HandleAction(Action::kPreview);
  CHECK(r_stop_modes.stop_preview);
  CHECK(r_stop_modes.restore_menu_bgm);

  // Unimported DOAX2 tab ignores track toggle & picker assign.
  st.SelectPage(Page::kPlaylist);
  st.SelectGame(Game::kDoaX2);
  CHECK(st.ImportedCount(Game::kDoaX2) == 0);
  CHECK(st.playlist_focus() == PlaylistFocus::kGames);
  CHECK(!st.ApplyBatch(Batch::kAll).config_changed);

  // Root cancel saves & closes with release guard.
  const StepResult r_close = st.HandleAction(Action::kCancel);
  CHECK(r_close.close);
  CHECK(r_close.save_config);
  CHECK(r_close.stop_preview);
  CHECK(r_close.restore_menu_bgm);
  CHECK(!r_close.menu_config_changed);
  CHECK(r_close.arm_release_guard);
  CHECK(st.is_closed());

  // Changing menu_slot flags menu_config_changed on close.
  UiState st_menu;
  st_menu.Init(DefaultConfig(), SampleTracks());
  st_menu.SelectPage(Page::kScreens);
  st_menu.HandleAction(Action::kRight);
  const StepResult r_menu = st_menu.HandleAction(Action::kCancel);
  CHECK(r_menu.close);
  CHECK(r_menu.menu_config_changed);
}

void TestMouseHelpers() {
  UiState st;
  st.Init(DefaultConfig(), SampleTracks());

  const StepResult r_m = st.ClickModeRow(static_cast<int>(ModeRow::kKeepCrashClub), 0);
  CHECK(r_m.config_changed);
  CHECK(!st.config().keep_crash_club);

  const StepResult r_s = st.ClickScreenRow(static_cast<int>(ScreenRow::kCharSelect), 1);
  CHECK(r_s.config_changed);
  CHECK(st.config().char_select_slot.mode == SlotMode::kPlaylist);

  const StepResult r_tb = st.ClickToolbar(ToolbarItem::kNone);
  CHECK(r_tb.config_changed);
  CHECK(st.ActiveCount(Game::kDoa4) == 0);

  const StepResult r_tr = st.ClickTrack(0, /*right_click_preview=*/true);
  CHECK(r_tr.toggle_preview_track_id.has_value());
  CHECK(*r_tr.toggle_preview_track_id == "doa4:bgm_kas");
}

}  // namespace

int main() {
  TestPageSwitchingAndModeControls();
  TestControllerNavigablePlaylistToolbarAndGames();
  TestFourScreensAndTrackPicker();
  TestResetTwoPressArmDisarmAndConfirm();
  TestPreviewUnimportedAndCloseGuard();
  TestMouseHelpers();

  if (g_failures == 0) {
    std::printf("PASSED: %d checks, 0 failures\n", g_checks);
    return 0;
  }
  std::fprintf(stderr, "FAILED: %d checks, %d failures\n", g_checks, g_failures);
  return 1;
}
