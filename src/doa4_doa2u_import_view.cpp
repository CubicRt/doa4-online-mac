// The DOA2U one-pick import's ImGui view. See doa4_doa2u_import_view.h.

#include "doa4_doa2u_import_view.h"

#include <imgui.h>

#include <string>

#include "doa4_utf8.h"

namespace doa4::doa2u_import {

namespace {

void Wrapped(const std::string& text, const ImVec4* color = nullptr) {
  ImGui::PushTextWrapPos(0.0f);
  if (color) {
    ImGui::TextColored(*color, "%s", text.c_str());
  } else {
    ImGui::TextUnformatted(text.c_str());
  }
  ImGui::PopTextWrapPos();
}

void Notes(const DrawHooks& hooks) {
  for (const std::string& note : hooks.notes) {
    if (!note.empty()) Wrapped(note);
  }
}

void Choice(Flow& flow, const DrawHooks& hooks) {
  Wrapped(std::string(kSectionTitle));
  // P11: the download note, right under the title, when a download is due (a release exe without its importer). A copy
  // per frame: DownloadNote() returns a reference into a cache that the next Finish resets (T3-m4).
  const std::string note = flow.DownloadNote();
  if (!note.empty()) Wrapped(note);
  ImGui::BeginDisabled(!hooks.enabled);
  if (ImGui::Button("Choose disc image (.iso)...##doa2u")) hooks.defer([&flow] { flow.ChooseImage(); });
  ImGui::SameLine();
  ImGui::AlignTextToFramePadding();
  ImGui::TextUnformatted("or");
  ImGui::SameLine();
  if (ImGui::Button("Choose DOA2U folder...##doa2u")) hooks.defer([&flow] { flow.ChooseFolder(); });
  ImGui::EndDisabled();
  DrawDoa2uChosenLine(flow);
  if (!flow.source().empty() && hooks.enabled) {
    ImGui::SameLine();
    if (ImGui::SmallButton("Clear##doa2u")) flow.Clear();
  }
  DrawStageTextures(hooks.textures, hooks.enabled, hooks.defer);
  Notes(hooks);
}

}  // namespace

void DrawDoa2uChosenLine(const Flow& flow) {
  if (flow.source().empty()) return;
  Wrapped(std::string(kChosenPrefix) + Utf8(flow.source()));
}

void DrawStageTextures(const doa2u_upscale::ChoiceHooks& hooks, bool can_import, const std::function<void(std::function<void()>)>& defer) {
  if (!hooks.view) return;
  const doa2u_upscale::ChoiceView v = hooks.view(can_import);
  if (!v.shown) return;
  const ImVec4 red(1.0f, 0.45f, 0.4f, 1.0f), yellow(1.0f, 0.85f, 0.4f, 1.0f);
  ImGui::PushID("stage_textures");
  Wrapped(v.title);
  ImGui::BeginDisabled(!v.enabled);
  const auto option = [&](std::string_view label, bool upscaled, const std::string& text) {
    if (ImGui::RadioButton(std::string(label).c_str(), v.upscaled == upscaled) && v.upscaled != upscaled) {
      defer([choose = hooks.choose, upscaled] { choose(upscaled); });
    }
    ImGui::SameLine();
    Wrapped("- " + text);
  };
  option(doa2u_upscale::kUpscaledLabel, true, v.upscaled_text);
  option(doa2u_upscale::kOriginalLabel, false, v.original_text);
  ImGui::EndDisabled();
  if (!v.error.empty()) Wrapped(v.error, &red);
  if (!v.next_start.empty()) Wrapped(v.next_start, &yellow);
  // In front of the line, whose length changes all the time, so that they stay where they are. One takes the other's place, with the
  // same id, so that a gamepad's highlight stays there. While a download waits longer there are both. A press of `Try again` ends that,
  // so the two then change their ids, and the highlight is on `Stop`.
  static int id = 0;
  const auto label = [](const char* text, int n) { return std::string(text) + "###upscaling" + std::to_string(n); };
  if (v.stop && ImGui::Button(label("Stop", id).c_str())) defer(hooks.stop);
  if (v.stop && v.try_again) ImGui::SameLine();
  if (v.try_again && ImGui::Button(label("Try again", v.stop ? 1 - id : id).c_str())) {
    if (v.stop) id = 1 - id;
    defer(hooks.try_again);
  }
  if (!v.line.empty()) {
    if (v.stop || v.try_again) {
      ImGui::SameLine();
      ImGui::AlignTextToFramePadding();
    }
    Wrapped(v.line);
  }
  ImGui::PopID();
}

void DrawDoa2uImport(Flow& flow, const DrawHooks& hooks) {
  const ImVec4 red(1.0f, 0.45f, 0.4f, 1.0f), green(0.55f, 0.9f, 0.55f, 1.0f);
  switch (flow.stage()) {
    case Stage::kChoose:
      Choice(flow, hooks);
      if (hooks.update_stages) {
        ImGui::BeginDisabled(!hooks.enabled);
        if (ImGui::Button((std::string(kUpdateStagesButton) + "##doa2u").c_str())) hooks.defer(hooks.update_stages);
        ImGui::EndDisabled();
      }
      if (hooks.start_import) {
        ImGui::BeginDisabled(!hooks.enabled || flow.source().empty());
        const std::string label = (hooks.import_label.empty() ? std::string("Import") : hooks.import_label) + "##doa2u";
        if (ImGui::Button(label.c_str())) hooks.defer(hooks.start_import);
        ImGui::EndDisabled();
      }
      if (!hooks.enabled && !hooks.disabled_text.empty()) Wrapped(hooks.disabled_text);
      break;
    case Stage::kQueued:
    case Stage::kRunning: {
      Wrapped(std::string(kSectionTitle));
      if (flow.update()) {
        Wrapped(std::string(kUpdatingLine));
      } else {
        DrawDoa2uChosenLine(flow);
      }
      const Progress& p = flow.progress();
      ImGui::ProgressBar(float(ProgressFraction(p)), ImVec2(-1.0f, 0.0f));
      Wrapped(ProgressText(p));
      if (ImGui::Button("Cancel##doa2u")) flow.Cancel();
      DrawStageTextures(hooks.textures, hooks.enabled, hooks.defer);
      break;
    }
    case Stage::kResult: {
      Wrapped(std::string(kSectionTitle));
      for (const ResultLine& line : flow.ResultScreen()) Wrapped(line.text, line.good ? &green : &red);
      Notes(hooks);
      const bool restart = flow.result() && flow.result()->restart_needed;
      if (restart && hooks.restart && ImGui::Button("Restart now##doa2u")) hooks.restart();
      if (flow.back_offered() && ImGui::Button(flow.update() ? "Back##doa2u" : "Choose another...##doa2u")) flow.Back();  // X2's gate
      DrawStageTextures(hooks.textures, hooks.enabled, hooks.defer);
      break;
    }
  }
}

}  // namespace doa4::doa2u_import
