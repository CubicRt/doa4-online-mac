// Pure, SDK-free per-checkbox gating logic for DOA2U, DOA3, and DOAX2 importers.
// Cross-platform C++23 (no rex/ SDK, Windows, or ImGui headers).
#pragma once

#include <string>
#include <string_view>

#include "doa4_jukebox_catalog.h"

namespace doa4::jukebox_import {

using doa4::jukebox::Game;

struct CheckGate {
  bool costumes_enabled = true;
  std::string costumes_why;
  bool music_enabled = true;
  std::string music_why;
  bool start_enabled = false;
  std::string start_why;
  std::string button_label;
};

inline CheckGate EvaluateGate(Game game, bool has_source, bool want_costumes, bool want_music,
                              std::string_view costume_disabled_why, bool session_locked,
                              bool music_busy) {
  CheckGate gate;

  // Per-checkbox enablement: costume-only gates (vanilla mode, online lobby connected,
  // costume mutual exclusion, missing Python engine) disable ONLY Costumes.
  if (session_locked) {
    gate.costumes_enabled = false;
    gate.costumes_why = costume_disabled_why.empty() ? "off: online match in progress"
                                                     : std::string(costume_disabled_why);
    gate.music_enabled = false;
    gate.music_why = "off: online match in progress";
  } else {
    if (!costume_disabled_why.empty()) {
      gate.costumes_enabled = false;
      gate.costumes_why = std::string(costume_disabled_why);
    }
    if (music_busy) {
      gate.music_enabled = false;
      gate.music_why = "importing music...";
    }
  }

  const bool do_costumes = want_costumes && gate.costumes_enabled;
  const bool do_music = want_music && gate.music_enabled;

  const char* game_name = doa4::jukebox::GameDisplayName(game);
  if (!game_name || game_name[0] == '\0') game_name = "game";
  const char* costume_word = (game == Game::kDoaX2) ? "swimsuits" : "costumes";

  auto make_label = [&](bool inc_costumes, bool inc_music) -> std::string {
    std::string label = "Import ";
    label += game_name;
    if (inc_costumes && inc_music) {
      label += ' ';
      label += costume_word;
      label += " & music...";
    } else if (inc_music) {
      label += " music...";
    } else if (inc_costumes) {
      label += ' ';
      label += costume_word;
      label += "...";
    } else {
      label += "...";
    }
    return label;
  };

  if (do_costumes || do_music) {
    gate.button_label = make_label(do_costumes, do_music);
  } else {
    gate.button_label = make_label(want_costumes, want_music);
  }

  if (session_locked) {
    gate.start_enabled = false;
    gate.start_why = gate.music_why;
  } else if (music_busy) {
    gate.start_enabled = false;
    gate.start_why = gate.music_why;
  } else if (!want_costumes && !want_music) {
    gate.start_enabled = false;
    gate.start_why = "Select costumes or music to import";
  } else if (!do_costumes && !do_music) {
    gate.start_enabled = false;
    gate.start_why = want_costumes ? gate.costumes_why : gate.music_why;
  } else if (!has_source) {
    gate.start_enabled = false;
    gate.start_why = "Choose a disc image or folder first";
  } else {
    gate.start_enabled = true;
    gate.start_why.clear();
  }

  return gate;
}

}  // namespace doa4::jukebox_import
