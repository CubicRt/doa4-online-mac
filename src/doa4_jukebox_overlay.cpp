#include "doa4_jukebox_overlay.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

#include <rex/hid/pad.h>
#include <rex/hid/pad_calibration.h>
#include <rex/logging/log_category.h>
#include <rex/netplay/hid_control.h>

#include "doa4_button_prompts.h"
#include "doa4_costume_filter_overlay.h"
#include "doa4_hitboxes.h"
#include "doa4_jukebox_runtime.h"

namespace doa4::jukebox_ui {

namespace {

using jukebox::Batch;
using jukebox::Game;
using jukebox::SlotConfig;
using jukebox::SlotMode;
using jukebox::TrackInfo;

constexpr float kVirtW = 1280.0f;
constexpr float kVirtH = 720.0f;

constexpr uint16_t kPadX = 0x4000u;
constexpr uint16_t kPadY = 0x8000u;
constexpr uint8_t kTriggerThresh = 120u;

constexpr double kRepeatInitialDelay = 0.34;
constexpr double kRepeatInterval = 0.068;

constexpr float kHeaderX = 48.0f;
constexpr float kHeaderY = 26.0f;
constexpr float kHeaderW = 1184.0f;
constexpr float kHeaderH = 64.0f;

constexpr float kLeftX = 48.0f;
constexpr float kLeftY = 104.0f;
constexpr float kLeftW = 460.0f;
constexpr float kLeftH = 540.0f;

constexpr float kRightX = 524.0f;
constexpr float kRightY = 104.0f;
constexpr float kRightW = 708.0f;
constexpr float kRightH = 540.0f;

constexpr float kFooterX = 48.0f;
constexpr float kFooterY = 656.0f;
constexpr float kFooterW = 1184.0f;
constexpr float kFooterH = 40.0f;

constexpr float kTrackRowH = 42.0f;

constexpr double kTwoPi = 6.283185307179586;
constexpr int64_t kStaleSettingsRowMs = 150;
ImFont* g_settings_label_font = nullptr;

int64_t OverlayNowMs() noexcept {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

struct LeftRowLayout {
  LeftRow row;
  float y;
  float h;
  const char* label;
  const char* section_before;
};

constexpr std::array<LeftRowLayout, 10> kLeftRows = {{
    {LeftRow::kPreset, 144.0f, 34.0f, "Preset", nullptr},
    {LeftRow::kPlayOrder, 183.0f, 34.0f, "Play Order", nullptr},
    {LeftRow::kFightBgm, 244.0f, 34.0f, "Fight BGM", "VERSUS / ONLINE / SURVIVAL / TEAM / WATCH / REPLAYS"},
    {LeftRow::kKeepCrashClub, 283.0f, 34.0f, "Keep Crash Club BGM", nullptr},
    {LeftRow::kKeepHaloStage, 322.0f, 34.0f, "Keep Nassau Station (Halo)", nullptr},
    {LeftRow::kStoryBgm, 383.0f, 34.0f, "Mode BGM", "STORY / TIME ATTACK"},
    {LeftRow::kMainMenu, 444.0f, 42.0f, "Main Menu", "MENUS & SPARRING"},
    {LeftRow::kOnlineMenu, 491.0f, 42.0f, "DOA Online", nullptr},
    {LeftRow::kSparring, 538.0f, 42.0f, "Sparring", nullptr},
    {LeftRow::kReset, 592.0f, 36.0f, "Reset to Default", nullptr},
}};

ImU32 Col(uint8_t r, uint8_t g, uint8_t b, float a = 1.0f) {
  const int ai = std::clamp(static_cast<int>(std::lround(a * 255.0f)), 0, 255);
  return IM_COL32(r, g, b, ai);
}

struct Canvas {
  ImDrawList* dl = nullptr;
  float ox = 0.0f;
  float oy = 0.0f;
  float sx = 1.0f;
  float sy = 1.0f;
  float s = 1.0f;
  ImFont* font = nullptr;

  ImVec2 Pt(float vx, float vy) const { return ImVec2(ox + vx * sx, oy + vy * sy); }
  float Px(float vx) const { return ox + vx * sx; }
  float Py(float vy) const { return oy + vy * sy; }
  float W(float vw) const { return vw * sx; }
  float H(float vh) const { return vh * sy; }
  float FontPx(float v) const { return std::max(9.0f, v * s); }

  bool Hovered(float vx, float vy, float vw, float vh, const ImVec2& mp) const {
    return mp.x >= Px(vx) && mp.x <= Px(vx + vw) && mp.y >= Py(vy) && mp.y <= Py(vy + vh);
  }

  void DrawFrostedPanel(float vx, float vy, float vw, float vh, float bg_alpha = 0.86f) const {
    const float x0 = std::floor(Px(vx));
    const float y0 = std::floor(Py(vy));
    const float x1 = std::ceil(Px(vx + vw));
    const float y1 = std::ceil(Py(vy + vh));
    const float border = std::max(1.2f, 1.5f * s);
    dl->AddRectFilled(ImVec2(x0 + 2.0f * s, y0 + 2.0f * s),
                      ImVec2(x1 + 2.0f * s, y1 + 2.0f * s), Col(4, 6, 10, 0.45f));
    dl->AddRectFilledMultiColor(ImVec2(x0, y0), ImVec2(x1, y1), Col(22, 31, 46, bg_alpha),
                                Col(22, 31, 46, bg_alpha), Col(13, 19, 30, bg_alpha + 0.04f),
                                Col(13, 19, 30, bg_alpha + 0.04f));
    // Cool silver top bevel line matching DOA4 retail panels.
    dl->AddLine(ImVec2(x0 + border, y0 + border), ImVec2(x1 - border, y0 + border),
                Col(210, 224, 242, 0.52f), std::max(1.0f, s));
    dl->AddLine(ImVec2(x0 + border, y1 - border), ImVec2(x1 - border, y1 - border),
                Col(60, 72, 90, 0.45f), std::max(1.0f, s));
    dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), Col(12, 16, 22, 0.96f), 0.0f, 0, border);
    dl->AddRect(ImVec2(x0 + border, y0 + border), ImVec2(x1 - border, y1 - border),
                Col(150, 168, 192, 0.22f), 0.0f, 0, 1.0f);
  }

  void DrawMetallicBlankBar(float vx, float vy, float vw, float vh, float pulse_alpha,
                            bool warm_tint = false) const {
    const float x0 = std::floor(Px(vx));
    const float y0 = std::floor(Py(vy));
    const float x1 = std::ceil(Px(vx + vw));
    const float y1 = std::ceil(Py(vy + vh));
    const float ym = y0 + (y1 - y0) * 0.52f;
    const float border = std::max(1.0f, 1.4f * s);
    const float a = std::clamp(pulse_alpha, 0.0f, 1.0f);

    dl->AddRectFilled(ImVec2(x0 + 1.5f * s, y0 + 1.5f * s),
                      ImVec2(x1 + 1.5f * s, y1 + 1.5f * s), Col(6, 8, 12, 0.48f * a));
    if (warm_tint) {
      dl->AddRectFilledMultiColor(ImVec2(x0, y0), ImVec2(x1, ym), Col(252, 228, 184, 0.96f * a),
                                  Col(252, 228, 184, 0.96f * a), Col(255, 244, 220, 0.98f * a),
                                  Col(255, 244, 220, 0.98f * a));
      dl->AddRectFilledMultiColor(ImVec2(x0, ym), ImVec2(x1, y1), Col(234, 200, 144, 0.96f * a),
                                  Col(234, 200, 144, 0.96f * a), Col(198, 160, 102, 0.95f * a),
                                  Col(198, 160, 102, 0.95f * a));
    } else {
      dl->AddRectFilledMultiColor(ImVec2(x0, y0), ImVec2(x1, ym), Col(236, 242, 250, 0.94f * a),
                                  Col(236, 242, 250, 0.94f * a), Col(255, 255, 255, 0.98f * a),
                                  Col(255, 255, 255, 0.98f * a));
      dl->AddRectFilledMultiColor(ImVec2(x0, ym), ImVec2(x1, y1), Col(218, 226, 238, 0.96f * a),
                                  Col(218, 226, 238, 0.96f * a), Col(174, 186, 202, 0.95f * a),
                                  Col(174, 186, 202, 0.95f * a));
    }
    dl->AddLine(ImVec2(x0 + border, y0 + border), ImVec2(x1 - border, y0 + border),
                Col(255, 255, 255, 0.85f * a), 1.0f);
    dl->AddLine(ImVec2(x0 + border, y1 - border), ImVec2(x1 - border, y1 - border),
                Col(100, 112, 128, 0.80f * a), 1.0f);
    dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), Col(20, 26, 36, 0.96f * a), 0.0f, 0, border);
  }

  void DrawPlate(float vx, float vy, float vw, float vh, const char* label, float font_v,
                 bool arrows = false, float plate_alpha = 1.0f, float arrow_alpha = 1.0f) const {
    MetallicPlateStyle st;
    st.box_x = Px(vx);
    st.box_y = Py(vy);
    st.box_w = W(vw);
    st.box_h = H(vh);
    st.font_size = font_v * s;
    st.arrow_size = 7.0f * s;
    st.arrow_gap = 5.0f * s;
    st.ui_scale_x = sx;
    st.ui_scale_y = sy;
    st.draw_arrows = arrows;
    st.plate_alpha = plate_alpha;
    st.text_alpha = plate_alpha;
    st.arrow_alpha = arrow_alpha;
    DrawMetallicPlate(dl, st, label);
  }

  void DrawTextShadow(float vx, float vy, float size_v, ImU32 col, std::string_view text) const {
    const float fs = FontPx(size_v);
    const std::string tmp(text);
    dl->AddText(font, fs, ImVec2(Px(vx) + std::max(1.0f, s), Py(vy) + std::max(1.0f, s)),
                Col(0, 0, 0, 0.72f), tmp.c_str());
    dl->AddText(font, fs, Pt(vx, vy), col, tmp.c_str());
  }

  float MeasureText(float size_v, std::string_view text) const {
    const float fs = FontPx(size_v);
    return font->CalcTextSizeA(fs, FLT_MAX, 0.0f, text.data(), text.data() + text.size()).x /
           std::max(0.01f, sx);
  }

  std::string FitText(float size_v, std::string_view text, float max_vw) const {
    if (text.empty() || max_vw <= 4.0f) return {};
    if (MeasureText(size_v, text) <= max_vw) return std::string(text);
    std::string out(text);
    while (out.size() > 3 && MeasureText(size_v, out + "...") > max_vw) {
      out.pop_back();
    }
    return out + "...";
  }

  void DrawChevron(float cx_v, float cy_v, float sz_v, bool right, ImU32 fill,
                   float alpha = 1.0f) const {
    const float cx = Px(cx_v);
    const float cy = Py(cy_v);
    const float hs = sz_v * s;
    const ImU32 f = (fill & 0x00FFFFFFu) |
                    (static_cast<ImU32>(std::clamp(static_cast<int>(alpha * 255.0f), 0, 255))
                     << 24);
    const ImU32 edge = Col(16, 20, 28, 0.9f * alpha);
    if (right) {
      const ImVec2 p0(cx + hs, cy);
      const ImVec2 p1(cx - hs * 0.65f, cy - hs * 0.9f);
      const ImVec2 p2(cx - hs * 0.65f, cy + hs * 0.9f);
      dl->AddTriangleFilled(p0, p1, p2, f);
      dl->AddTriangle(p0, p1, p2, edge, std::max(1.0f, s));
    } else {
      const ImVec2 p0(cx - hs, cy);
      const ImVec2 p1(cx + hs * 0.65f, cy - hs * 0.9f);
      const ImVec2 p2(cx + hs * 0.65f, cy + hs * 0.9f);
      dl->AddTriangleFilled(p0, p1, p2, f);
      dl->AddTriangle(p0, p1, p2, edge, std::max(1.0f, s));
    }
  }

  void DrawEqBars(float vx, float vy, float vw, float vh, bool active, double t_sec,
                  bool on_light) const {
    constexpr int kBars = 5;
    const float gap = vw * 0.08f;
    const float bar_w = (vw - gap * (kBars - 1)) / kBars;
    for (int i = 0; i < kBars; ++i) {
      const float phase = static_cast<float>(t_sec * (7.5 + i * 1.9) + i * 1.3);
      const float frac = active ? (0.25f + 0.72f * (0.5f + 0.5f * std::sin(phase))) : 0.16f;
      const float bh = vh * frac;
      const float bx = vx + i * (bar_w + gap);
      const float by = vy + vh - bh;
      const ImU32 c = on_light ? (active ? Col(28, 42, 66, 0.95f) : Col(80, 92, 110, 0.55f))
                               : (active ? Col(218, 236, 255, 0.96f) : Col(120, 138, 160, 0.45f));
      dl->AddRectFilled(Pt(bx, by), Pt(bx + bar_w, vy + vh), c, std::max(1.0f, s * 0.8f));
    }
  }
};

struct PromptGlyphs {
  const char* a = "A";
  const char* b = "B";
  const char* x = "X";
  const char* y = "Y";
  const char* lb = "LB";
  const char* rb = "RB";
  const char* lt = "LT";
  const char* rt = "RT";
  ImU32 col_a = IM_COL32(68, 186, 78, 255);
  ImU32 col_b = IM_COL32(224, 68, 62, 255);
  ImU32 col_x = IM_COL32(58, 134, 230, 255);
  ImU32 col_y = IM_COL32(236, 198, 52, 255);
  bool white_discs = false;
};

PromptGlyphs GlyphsForStyle(prompts::Style style) {
  PromptGlyphs g;
  switch (style) {
    case prompts::Style::kXbox:
      break;
    case prompts::Style::kPlayStation:
      g.a = "X";
      g.b = "O";
      g.x = "[]";
      g.y = "^";
      g.lb = "L1";
      g.rb = "R1";
      g.lt = "L2";
      g.rt = "R2";
      g.col_a = IM_COL32(84, 146, 240, 255);
      g.col_b = IM_COL32(232, 86, 98, 255);
      g.col_x = IM_COL32(222, 114, 182, 255);
      g.col_y = IM_COL32(52, 192, 152, 255);
      break;
    case prompts::Style::kPlayStationWhite:
      g.a = "X";
      g.b = "O";
      g.x = "[]";
      g.y = "^";
      g.lb = "L1";
      g.rb = "R1";
      g.lt = "L2";
      g.rt = "R2";
      g.col_a = g.col_b = g.col_x = g.col_y = IM_COL32(236, 240, 248, 250);
      g.white_discs = true;
      break;
    case prompts::Style::kSwitch:
      g.a = "B";
      g.b = "A";
      g.x = "Y";
      g.y = "X";
      g.lb = "L";
      g.rb = "R";
      g.lt = "ZL";
      g.rt = "ZR";
      g.col_a = g.col_b = g.col_x = g.col_y = IM_COL32(236, 240, 248, 250);
      g.white_discs = true;
      break;
    case prompts::Style::kSteam:
      g.lb = "L1";
      g.rb = "R1";
      g.lt = "L2";
      g.rt = "R2";
      g.col_a = g.col_b = g.col_x = g.col_y = IM_COL32(236, 240, 248, 250);
      g.white_discs = true;
      break;
  }
  return g;
}

float DrawGlyphCap(const Canvas& c, float vx, float cy_v, const char* txt, bool round_btn,
                   ImU32 fill, bool dark_text, const char* action_label) {
  const float h_v = 22.0f;
  const float y_v = cy_v - h_v * 0.5f;
  const float fs = 12.0f;
  const float tw = c.MeasureText(fs, txt);
  const float w_v = round_btn ? std::max(22.0f, tw + 10.0f) : std::max(30.0f, tw + 12.0f);
  if (round_btn) {
    const ImVec2 center = c.Pt(vx + w_v * 0.5f, cy_v);
    const float r = (h_v * 0.5f) * c.s;
    c.dl->AddCircleFilled(center, r, fill, 20);
    c.dl->AddCircle(center, r, Col(18, 22, 28, 0.92f), 20, std::max(1.0f, 1.2f * c.s));
  } else {
    c.dl->AddRectFilled(c.Pt(vx, y_v), c.Pt(vx + w_v, y_v + h_v), Col(224, 232, 244, 0.92f),
                        3.5f * c.s);
    c.dl->AddRect(c.Pt(vx, y_v), c.Pt(vx + w_v, y_v + h_v), Col(24, 30, 38, 0.95f), 3.5f * c.s,
                  0, std::max(1.0f, 1.2f * c.s));
  }
  const ImU32 fg = (round_btn && !dark_text) ? Col(252, 254, 255, 0.98f) : Col(20, 24, 32, 0.98f);
  const float fpx = c.FontPx(fs);
  const ImVec2 tsz = c.font->CalcTextSizeA(fpx, FLT_MAX, 0.0f, txt);
  c.dl->AddText(c.font, fpx, ImVec2(c.Px(vx + w_v * 0.5f) - tsz.x * 0.5f, c.Py(cy_v) - tsz.y * 0.5f),
                fg, txt);
  const float lx = vx + w_v + 6.0f;
  const float label_fs = 13.5f;
  const float lfpx = c.FontPx(label_fs);
  const ImVec2 lsz = c.font->CalcTextSizeA(lfpx, FLT_MAX, 0.0f, action_label);
  c.dl->AddText(c.font, lfpx, ImVec2(c.Px(lx), c.Py(cy_v) - lsz.y * 0.5f), Col(228, 236, 248, 0.95f),
                action_label);
  return (w_v + 6.0f + lsz.x / std::max(0.01f, c.sx) + 18.0f);
}

std::string FormatSlotSummary(const UiState& st, const SlotConfig& slot) {
  switch (slot.mode) {
    case SlotMode::kDefault:
      return "Default";
    case SlotMode::kPlaylist:
      return "Playlist";
    case SlotMode::kPinned:
      if (slot.track_id.empty()) return "Pick Track...";
      return st.FindTrackTitle(slot.track_id);
  }
  return "Default";
}

bool IsBattleCategory(std::string_view cat) {
  return cat.empty() || cat == "Battle" || cat == "Fight" || cat == "Character" || cat == "Remix" ||
         cat == "Stage";
}

std::string FormatMmSs(int total_sec) {
  const int clamped = std::max(0, total_sec);
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%d:%02d", clamped / 60, clamped % 60);
  return std::string(buf);
}

std::string FormatNowPlayingTiming(double pos_sec, double dur_sec) {
  const int dur_i = (dur_sec > 0.5) ? std::max(1, static_cast<int>(std::lround(dur_sec))) : 0;
  int pos_i = std::max(0, static_cast<int>(std::floor(pos_sec)));
  if (dur_i > 0) pos_i = std::min(pos_i, dur_i);
  if (dur_i > 0) {
    return FormatMmSs(pos_i) + " / " + FormatMmSs(dur_i);
  }
  return FormatMmSs(pos_i);
}

std::string FormatRowTiming(double pos_sec, double dur_sec, bool is_playing) {
  const int dur_i = (dur_sec > 0.5) ? std::max(1, static_cast<int>(std::lround(dur_sec))) : 0;
  if (is_playing) {
    int pos_i = std::max(0, static_cast<int>(std::floor(pos_sec)));
    if (dur_i > 0) pos_i = std::min(pos_i, dur_i);
    if (dur_i > 0) {
      return FormatMmSs(pos_i) + " / " + FormatMmSs(dur_i);
    }
    return FormatMmSs(pos_i);
  }
  if (dur_i <= 0) return {};
  return FormatMmSs(dur_i);
}

// Draws tracked uppercase text and transforms the emitted glyph vertices so the rendered ink
// height equals `target_h_px`, aspect ratio is stretched horizontally by `stretch_x`, the right
// edge lands exactly at `right_px + off_x`, and vertical center lands at `center_y_px + off_y`.
void DrawMatchedSettingsLabelPass(ImDrawList* dl, ImFont* font, float base_font_px,
                                  float tracking_px, float target_h_px, float stretch_x,
                                  float right_px, float center_y_px, float off_x, float off_y,
                                  ImU32 col, const char* text) {
  if (!dl || !font || !text || !*text) return;
  const int vtx_begin = dl->VtxBuffer.Size;
  const size_t len = std::strlen(text);
  float cx = 0.0f;
  for (size_t i = 0; i < len; ++i) {
    const char ch[2] = {text[i], '\0'};
    dl->AddText(font, base_font_px, ImVec2(cx, 0.0f), col, ch, ch + 1);
    cx += font->CalcTextSizeA(base_font_px, FLT_MAX, 0.0f, ch, ch + 1).x + tracking_px;
  }
  const int vtx_end = dl->VtxBuffer.Size;
  if (vtx_end <= vtx_begin) return;

  float min_x = dl->VtxBuffer[vtx_begin].pos.x;
  float max_x = min_x;
  float min_y = dl->VtxBuffer[vtx_begin].pos.y;
  float max_y = min_y;
  for (int i = vtx_begin + 1; i < vtx_end; ++i) {
    const ImVec2& p = dl->VtxBuffer[i].pos;
    min_x = std::min(min_x, p.x);
    max_x = std::max(max_x, p.x);
    min_y = std::min(min_y, p.y);
    max_y = std::max(max_y, p.y);
  }
  const float actual_h = std::max(1.0f, max_y - min_y);
  const float scale_y = target_h_px / actual_h;
  const float scale_x = scale_y * stretch_x;
  const float src_cy = (min_y + max_y) * 0.5f;
  const float dst_right = right_px + off_x;
  const float dst_cy = center_y_px + off_y;

  for (int i = vtx_begin; i < vtx_end; ++i) {
    ImVec2& p = dl->VtxBuffer[i].pos;
    p.x = dst_right - (max_x - p.x) * scale_x;
    p.y = dst_cy + (p.y - src_cy) * scale_y;
  }
}

}  // namespace

void AddSettingsLabelFont(ImFontAtlas* atlas) {
  if (!atlas) return;
  static constexpr ImWchar kAsciiRanges[] = {0x0020, 0x007E, 0};
  static constexpr const char* kCandidates[] = {
#if defined(_WIN32)
      "C:\\Windows\\Fonts\\seguisb.ttf",
      "C:\\Windows\\Fonts\\YuGothB.ttc",
      "C:\\Windows\\Fonts\\arial.ttf",
#else
      "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
      "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
      "/usr/share/fonts/TTF/DejaVuSans.ttf",
#endif
  };
  std::error_code ec;
  for (const char* path : kCandidates) {
    if (!std::filesystem::exists(path, ec)) continue;
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    cfg.OversampleV = 2;
    cfg.PixelSnapH = false;
    g_settings_label_font = atlas->AddFontFromFileTTF(path, 48.0f, &cfg, kAsciiRanges);
    if (g_settings_label_font) {
      REXLOG_INFO("[doa4][JUKEBOX] settings label font: {}", path);
      return;
    }
  }
  REXLOG_INFO("[doa4][JUKEBOX] settings label font: default fallback");
}

SettingsLabelOverlayDialog::SettingsLabelOverlayDialog(rex::ui::IUISystem* ui_sys)
    : doa4::ui::ImGuiDialog(ui_sys) {}

void SettingsLabelOverlayDialog::OnDraw(ImGuiIO& io) {
  if (io.DisplaySize.x <= 0.0f || io.DisplaySize.y <= 0.0f) return;

  const jukebox::SettingsRowState st = jukebox::SnapshotSettingsRowState();
  if (!st.visible) return;
  const int64_t now_ms = OverlayNowMs();
  if (st.updated_ms > 0 && (now_ms - st.updated_ms) > kStaleSettingsRowMs) {
    jukebox::HideSettingsRow();
    return;
  }
  const float alpha = std::clamp(st.page_alpha, 0.0f, 1.0f);
  if (alpha <= 0.01f) return;

  const hitboxes::Viewport vp = hitboxes::ComputePresentViewport(
      io.DisplaySize.x, io.DisplaySize.y, 16.0f / 9.0f,
      rex::cvar::Query<bool>("present_letterbox"));
  if (vp.width <= 0.0f || vp.height <= 0.0f) return;

  const float sx = vp.width / kVirtW;
  const float sy = vp.height / kVirtH;
  ImFont* font = g_settings_label_font ? g_settings_label_font : ImGui::GetFont();
  if (!font) return;

  // Exact 1280x720 virtual placement matching retail WARNING / EXIT sprites pixel-for-pixel:
  //   right_x = 419.0, center_y = 387.0, cap_height = 13.3, stretch_x = 1.18, wide tracking.
  const float right_px = vp.x + 419.0f * sx;
  const float center_y_px = vp.y + 387.0f * sy;
  const float target_h_px = 13.3f * sy;
  const float base_font_px = std::max(12.0f, 20.0f * sy);
  const float tracking_px = 3.1f * sy;
  constexpr float kStretchX = 1.18f;
  constexpr const char* kLabel = "JUKEBOX";

  ImDrawList* dl = ImGui::GetBackgroundDrawList();
  dl->PushClipRect(ImVec2(vp.x, vp.y), ImVec2(vp.x + vp.width, vp.y + vp.height), true);

  if (st.selected) {
    // Smooth radial cobalt-blue halo matching retail selected WARNING sprite (RGB 104, 115, 252).
    const float glow_a = alpha * std::clamp(st.pulse, 0.55f, 1.0f);
    struct Ring {
      float radius_v;
      int steps;
      float alpha_mul;
    };
    constexpr std::array<Ring, 3> kRings = {{
        {3.0f, 12, 0.15f},
        {1.9f, 12, 0.34f},
        {1.0f, 8, 0.68f},
    }};
    for (const Ring& ring : kRings) {
      const ImU32 glow_col = Col(104, 115, 252, ring.alpha_mul * glow_a);
      for (int i = 0; i < ring.steps; ++i) {
        const float ang = static_cast<float>((kTwoPi * i) / ring.steps);
        const float ox = std::cos(ang) * ring.radius_v * sx;
        const float oy = std::sin(ang) * ring.radius_v * sy;
        DrawMatchedSettingsLabelPass(dl, font, base_font_px, tracking_px, target_h_px, kStretchX,
                                     right_px, center_y_px, ox, oy, glow_col, kLabel);
      }
    }
  } else {
    // Crisp dark top-left inset bevel strictly above the white strokes (zero bottom/right outline),
    // matching retail unselected WARNING / EXIT sprites.
    DrawMatchedSettingsLabelPass(dl, font, base_font_px, tracking_px, target_h_px, kStretchX,
                                 right_px, center_y_px, 0.0f, -1.45f * sy,
                                 Col(48, 48, 48, 0.78f * alpha), kLabel);
    DrawMatchedSettingsLabelPass(dl, font, base_font_px, tracking_px, target_h_px, kStretchX,
                                 right_px, center_y_px, -0.55f * sx, -1.05f * sy,
                                 Col(64, 64, 64, 0.38f * alpha), kLabel);
    DrawMatchedSettingsLabelPass(dl, font, base_font_px, tracking_px, target_h_px, kStretchX,
                                 right_px, center_y_px, 0.55f * sx, -1.05f * sy,
                                 Col(64, 64, 64, 0.30f * alpha), kLabel);
  }

  DrawMatchedSettingsLabelPass(dl, font, base_font_px, tracking_px, target_h_px, kStretchX,
                               right_px, center_y_px, 0.0f, 0.0f,
                               Col(255, 255, 255, 0.99f * alpha), kLabel);

  dl->PopClipRect();
}

JukeboxDialog::JukeboxDialog(rex::ui::IUISystem* ui_sys, JukeboxHost host)
    : doa4::ui::ImGuiDialog(ui_sys), host_(std::move(host)) {
  last_focused_track_.fill(-1);
  if (host_.runtime) {
    state_.Init(host_.runtime->GetConfig(), host_.runtime->GetAllCatalogTracks());
    if (const auto np = host_.runtime->NowPlaying()) {
      have_now_playing_ = true;
      now_playing_id_ = np->track_id;
      now_playing_title_ = np->title;
      now_playing_game_ = np->game;
      now_playing_is_preview_ = np->is_preview;
      now_playing_pos_sec_ = np->position_sec;
      now_playing_dur_sec_ = np->duration_sec;
      if (np->is_preview) state_.SyncPreviewTrack(np->track_id);
    }
  } else {
    state_.Init(jukebox::DefaultConfig(), {});
  }
}

JukeboxDialog::~JukeboxDialog() {
  nav_feed_.Stop();
}

std::optional<PadPress> JukeboxDialog::PadPressNow() const {
  if (!drive_slot_ || !drive_has_last_) return std::nullopt;
  if ((drive_last_buttons_ & (pad_menu::kB | pad_menu::kA)) == 0) return std::nullopt;
  return PadPress{*drive_slot_, drive_last_buttons_};
}

void JukeboxDialog::RefreshFromRuntimeIfNeeded() {
  if (!host_.runtime) return;
  if (const auto np = host_.runtime->NowPlaying()) {
    have_now_playing_ = true;
    now_playing_id_ = np->track_id;
    now_playing_title_ = np->title;
    now_playing_game_ = np->game;
    now_playing_is_preview_ = np->is_preview;
    now_playing_pos_sec_ = np->position_sec;
    now_playing_dur_sec_ = np->duration_sec;
    state_.SyncPreviewTrack(np->is_preview ? std::string_view(np->track_id) : std::string_view{});
  } else {
    have_now_playing_ = false;
    now_playing_id_.clear();
    now_playing_title_.clear();
    now_playing_is_preview_ = false;
    now_playing_pos_sec_ = 0.0;
    now_playing_dur_sec_ = 0.0;
    state_.SyncPreviewTrack({});
  }
}

void JukeboxDialog::ApplyStepResult(const StepResult& res) {
  if (res.config_changed && host_.runtime && !res.save_config) {
    host_.runtime->UpdateConfig(state_.config(), /*save_to_disk=*/false);
  }
  if (res.reset_triggered) {
    status_flash_ = "Settings reset to retail defaults.";
    status_flash_until_ = ImGui::GetTime() + 2.2;
  }
  if (res.picker_assigned) {
    status_flash_ = "Track assigned.";
    status_flash_until_ = ImGui::GetTime() + 1.8;
  }
  if (res.toggle_preview_track_id && host_.runtime) {
    if (res.stop_preview) {
      host_.runtime->StopPreviewAndRestoreMenu();
    } else if (!host_.runtime->StartPreview(*res.toggle_preview_track_id)) {
      status_flash_ = "Track unavailable for preview.";
      status_flash_until_ = ImGui::GetTime() + 2.0;
    }
    RefreshFromRuntimeIfNeeded();
  }
  if (res.close && !close_posted_) {
    close_posted_ = true;
    // Save BEFORE StopPreviewAndRestoreMenu so the restored menu BGM reflects the new config!
    if (res.save_config && host_.runtime) {
      host_.runtime->UpdateConfig(state_.config(), /*save_to_disk=*/true);
    }
    if ((res.stop_preview || res.restore_menu_bgm) && host_.runtime) {
      host_.runtime->StopPreviewAndRestoreMenu(res.menu_config_changed);
    }
    const bool arm_guard = res.arm_release_guard;
    const std::optional<PadPress> press = arm_guard ? PadPressNow() : std::nullopt;
    if (host_.close) {
      if (host_.defer) {
        auto close_fn = host_.close;
        host_.defer([close_fn = std::move(close_fn), arm_guard, press] {
          close_fn(arm_guard, press);
        });
      } else {
        host_.close(arm_guard, press);
      }
    } else {
      Close();
    }
  }
}

void JukeboxDialog::DrivePad(double now_sec) {
  namespace pm = doa4::pad_menu;
  if (close_posted_) return;
  rex::netplay::IHidTitleControl* hid =
      host_.hid ? host_.hid() : REX_INTERFACE(rex::netplay::IHidTitleControl);
  if (!hid) return;

  const auto sample = [hid](int slot, const rex::hid::PadState& g) {
    const rex::hid::PadCalibration cal = hid->GetPadCalibration(static_cast<uint32_t>(slot));
    const rex::hid::StickAxes left =
        rex::hid::ApplyStickCalibration(cal.left, g.thumb_lx, g.thumb_ly);
    return pm::PadSample{uint16_t(g.buttons), int16_t(left.x), int16_t(left.y)};
  };
  const auto any_jukebox_btn = [](const pm::PadSample& s, uint8_t lt, uint8_t rt) {
    return pm::AnyNavKeyDown(s) || (s.buttons & (pm::kLB | pm::kRB | kPadX | kPadY)) != 0 ||
           lt > kTriggerThresh || rt > kTriggerThresh;
  };

  pm::PadSample s{};
  uint8_t lt = 0;
  uint8_t rt = 0;
  bool has_sample = false;

  if (!drive_slot_) {
    // Wait for a fresh press starting from idle so opening Jukebox while A is held on Settings
    // row 6 never leaks an immediate confirm press into the Left Pane.
    for (int slot = 0; slot < 4; ++slot) {
      const rex::netplay::RawPadReading reading = hid->GetRawPadState(uint32_t(slot));
      if (reading.status == rex::netplay::RawPadStatus::kBusy) continue;
      if (reading.status != rex::netplay::RawPadStatus::kOk) {
        claim_seen_[size_t(slot)] = false;
        continue;
      }
      const pm::PadSample now = sample(slot, reading.state);
      const uint8_t nlt = reading.state.left_trigger;
      const uint8_t nrt = reading.state.right_trigger;
      if (claim_seen_[size_t(slot)] && any_jukebox_btn(now, nlt, nrt) &&
          !any_jukebox_btn(claim_last_[size_t(slot)], claim_last_lt_[size_t(slot)],
                           claim_last_rt_[size_t(slot)])) {
        drive_slot_ = slot;
        drive_last_buttons_ = claim_last_[size_t(slot)].buttons;
        drive_last_lt_ = claim_last_lt_[size_t(slot)];
        drive_last_rt_ = claim_last_rt_[size_t(slot)];
        drive_has_last_ = true;
        s = now;
        lt = nlt;
        rt = nrt;
        has_sample = true;
        break;
      }
      claim_last_[size_t(slot)] = now;
      claim_last_lt_[size_t(slot)] = nlt;
      claim_last_rt_[size_t(slot)] = nrt;
      claim_seen_[size_t(slot)] = true;
    }
  } else {
    const rex::netplay::RawPadReading reading = hid->GetRawPadState(uint32_t(*drive_slot_));
    if (reading.status == rex::netplay::RawPadStatus::kOk) {
      s = sample(*drive_slot_, reading.state);
      lt = reading.state.left_trigger;
      rt = reading.state.right_trigger;
      has_sample = true;
    } else if (reading.status != rex::netplay::RawPadStatus::kBusy) {
      nav_feed_.Stop();
      drive_has_last_ = false;
      nav_up_held_ = nav_down_held_ = nav_left_held_ = nav_right_held_ = false;
      repeat_dir_ = 0;
    }
  }

  if (!drive_slot_ || !has_sample) return;

  const uint16_t prev_btn = drive_has_last_ ? drive_last_buttons_ : s.buttons;
  const uint8_t prev_lt = drive_has_last_ ? drive_last_lt_ : lt;
  const uint8_t prev_rt = drive_has_last_ ? drive_last_rt_ : rt;
  drive_last_buttons_ = s.buttons;
  drive_last_lt_ = lt;
  drive_last_rt_ = rt;
  drive_has_last_ = true;

  const std::vector<pm::NavEvent> events = nav_feed_.Step(s);
  for (const pm::NavEvent& e : events) {
    switch (e.key) {
      case pm::Nav::kUp:
        nav_up_held_ = e.down;
        if (e.down) {
          repeat_dir_ = 1;
          repeat_next_sec_ = now_sec + kRepeatInitialDelay;
          ApplyStepResult(state_.HandleAction(Action::kUp));
        } else if (repeat_dir_ == 1) {
          repeat_dir_ = 0;
        }
        break;
      case pm::Nav::kDown:
        nav_down_held_ = e.down;
        if (e.down) {
          repeat_dir_ = 2;
          repeat_next_sec_ = now_sec + kRepeatInitialDelay;
          ApplyStepResult(state_.HandleAction(Action::kDown));
        } else if (repeat_dir_ == 2) {
          repeat_dir_ = 0;
        }
        break;
      case pm::Nav::kLeft:
        nav_left_held_ = e.down;
        if (e.down) {
          repeat_dir_ = 3;
          repeat_next_sec_ = now_sec + kRepeatInitialDelay;
          ApplyStepResult(state_.HandleAction(Action::kLeft));
        } else if (repeat_dir_ == 3) {
          repeat_dir_ = 0;
        }
        break;
      case pm::Nav::kRight:
        nav_right_held_ = e.down;
        if (e.down) {
          repeat_dir_ = 4;
          repeat_next_sec_ = now_sec + kRepeatInitialDelay;
          ApplyStepResult(state_.HandleAction(Action::kRight));
        } else if (repeat_dir_ == 4) {
          repeat_dir_ = 0;
        }
        break;
      case pm::Nav::kActivate:
        if (e.down) ApplyStepResult(state_.HandleAction(Action::kConfirm));
        break;
      case pm::Nav::kCancel:
        if (e.down) ApplyStepResult(state_.HandleAction(Action::kCancel));
        break;
    }
    if (close_posted_) return;
  }

  // Smooth hold repeat for D-pad / L-Stick.
  if (repeat_dir_ != 0 && now_sec >= repeat_next_sec_) {
    const bool still = (repeat_dir_ == 1 && nav_up_held_) || (repeat_dir_ == 2 && nav_down_held_) ||
                       (repeat_dir_ == 3 && nav_left_held_) ||
                       (repeat_dir_ == 4 && nav_right_held_);
    if (still) {
      repeat_next_sec_ = now_sec + kRepeatInterval;
      const Action act = (repeat_dir_ == 1) ? Action::kUp
                         : (repeat_dir_ == 2) ? Action::kDown
                         : (repeat_dir_ == 3) ? Action::kLeft
                                              : Action::kRight;
      ApplyStepResult(state_.HandleAction(act));
      if (close_posted_) return;
    } else {
      repeat_dir_ = 0;
    }
  }

  if (const int step = pm::TabStep(prev_btn, s.buttons)) {
    ApplyStepResult(state_.HandleAction(step < 0 ? Action::kTabPrev : Action::kTabNext));
  }
  const uint16_t pressed = uint16_t(s.buttons & ~prev_btn);
  if ((pressed & kPadX) != 0) ApplyStepResult(state_.HandleAction(Action::kPreview));
  if ((pressed & kPadY) != 0) ApplyStepResult(state_.HandleAction(Action::kToggleGame));
  const bool lt_edge = (lt > kTriggerThresh && prev_lt <= kTriggerThresh);
  const bool rt_edge = (rt > kTriggerThresh && prev_rt <= kTriggerThresh);
  if (lt_edge || rt_edge) ApplyStepResult(state_.HandleAction(Action::kSwitchPane));
}

void JukeboxDialog::HandleKeyboard(double /*now_sec*/) {
  if (close_posted_) return;
  if (ImGui::IsKeyPressed(ImGuiKey_UpArrow, true) || ImGui::IsKeyPressed(ImGuiKey_W, true)) {
    ApplyStepResult(state_.HandleAction(Action::kUp));
  }
  if (ImGui::IsKeyPressed(ImGuiKey_DownArrow, true) || ImGui::IsKeyPressed(ImGuiKey_S, true)) {
    ApplyStepResult(state_.HandleAction(Action::kDown));
  }
  if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow, true) || ImGui::IsKeyPressed(ImGuiKey_A, true)) {
    ApplyStepResult(state_.HandleAction(Action::kLeft));
  }
  if (ImGui::IsKeyPressed(ImGuiKey_RightArrow, true) || ImGui::IsKeyPressed(ImGuiKey_D, true)) {
    ApplyStepResult(state_.HandleAction(Action::kRight));
  }
  if (ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
      ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)) {
    ApplyStepResult(state_.HandleAction(Action::kConfirm));
  }
  if (ImGui::IsKeyPressed(ImGuiKey_Space, false)) {
    ApplyStepResult(state_.HandleAction(Action::kPreview));
  }
  if (ImGui::IsKeyPressed(ImGuiKey_Y, false)) {
    ApplyStepResult(state_.HandleAction(Action::kToggleGame));
  }
  if (ImGui::IsKeyPressed(ImGuiKey_LeftBracket, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false)) {
    ApplyStepResult(state_.HandleAction(Action::kTabPrev));
  }
  if (ImGui::IsKeyPressed(ImGuiKey_RightBracket, false) || ImGui::IsKeyPressed(ImGuiKey_E, false)) {
    ApplyStepResult(state_.HandleAction(Action::kTabNext));
  }
  if (ImGui::IsKeyPressed(ImGuiKey_Tab, false)) {
    ApplyStepResult(state_.HandleAction(Action::kSwitchPane));
  }
  if (ImGui::IsKeyPressed(ImGuiKey_Backspace, false)) {
    ApplyStepResult(state_.HandleAction(Action::kCancel));
  }
}

void JukeboxDialog::EnsureScrollVisible(int idx, float list_h, float row_h) {
  const size_t gi = static_cast<size_t>(state_.active_tab());
  if (gi >= scroll_target_y_.size()) return;
  const float top = idx * row_h;
  const float bot = top + row_h;
  if (top < scroll_target_y_[gi]) scroll_target_y_[gi] = top;
  if (bot > scroll_target_y_[gi] + list_h) scroll_target_y_[gi] = bot - list_h;
}

void JukeboxDialog::OnDraw(ImGuiIO& io) {
  if (close_posted_ || io.DisplaySize.x <= 0.0f || io.DisplaySize.y <= 0.0f) return;

  const double now_sec = ImGui::GetTime();
  if (open_sec_ < 0.0) open_sec_ = now_sec;
  ++frame_counter_;

  // When the ReXGlue Esc overlay is open on top of Jukebox, keep rendering Jukebox underneath like
  // any native DOA4 screen while pausing all pad/keyboard/mouse input until the overlay closes.
  const bool paused = host_.is_paused && host_.is_paused();
  bool just_resumed = false;
  if (paused) {
    nav_feed_.Stop();
    drive_slot_.reset();
    drive_has_last_ = false;
    claim_seen_.fill(false);
    nav_up_held_ = nav_down_held_ = nav_left_held_ = nav_right_held_ = false;
    repeat_dir_ = 0;
    was_paused_ = true;
  } else if (was_paused_) {
    was_paused_ = false;
    just_resumed = true;
    if (host_.runtime) {
      last_catalog_poll_sec_ = now_sec;
      state_.RefreshTracks(host_.runtime->GetAllCatalogTracks());
    }
  }
  const bool input_enabled = !paused && !just_resumed;

  if (host_.runtime && (now_sec - last_catalog_poll_sec_) >= 1.5) {
    last_catalog_poll_sec_ = now_sec;
    state_.RefreshTracks(host_.runtime->GetAllCatalogTracks());
  }
  RefreshFromRuntimeIfNeeded();
  if (input_enabled) {
    DrivePad(now_sec);
    if (close_posted_) return;
    HandleKeyboard(now_sec);
    if (close_posted_) return;
  }

  const hitboxes::Viewport vp = hitboxes::ComputePresentViewport(
      io.DisplaySize.x, io.DisplaySize.y, 16.0f / 9.0f, /*letterbox=*/true);
  if (vp.width <= 0.0f || vp.height <= 0.0f) return;

  // Full-display invisible window draws the edge-to-edge scrim and stays behind the Esc menu
  // whenever the user opens the emulator overlay on top of Jukebox.
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(io.DisplaySize, ImGuiCond_Always);
  ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
                           ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove |
                           ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoBringToFrontOnFocus |
                           ImGuiWindowFlags_NoFocusOnAppearing;
  if (paused) flags |= ImGuiWindowFlags_NoInputs;
  if (!ImGui::Begin("##doa4_jukebox_canvas", nullptr, flags)) {
    ImGui::End();
    return;
  }

  ImDrawList* dl = ImGui::GetWindowDrawList();
  Canvas c;
  c.dl = dl;
  c.ox = vp.x;
  c.oy = vp.y;
  c.sx = vp.width / kVirtW;
  c.sy = vp.height / kVirtH;
  c.s = std::min(c.sx, c.sy);
  c.font = ImGui::GetFont();

  const ImVec2 mp = input_enabled ? io.MousePos : ImVec2(-1e9f, -1e9f);
  const bool left_click = input_enabled && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
  const bool right_click = input_enabled && ImGui::IsMouseClicked(ImGuiMouseButton_Right);
  const float mouse_wheel = input_enabled ? io.MouseWheel : 0.0f;

  // 60-frame sinusoidal pulse matching DOA4's ui_TriangleWaveValue(..., 60).
  const float pulse = 0.80f + 0.20f * static_cast<float>(
                                          std::sin((double(frame_counter_ % 60u) / 60.0) * kTwoPi));
  const float arrow_blink = 0.35f + 0.65f * (0.5f + 0.5f * static_cast<float>(std::sin(now_sec * 6.0)));

  // Subtle dark scrim across the full display over DOA4's live 3D Settings backdrop.
  dl->AddRectFilled(ImVec2(0.0f, 0.0f), io.DisplaySize, Col(8, 12, 20, 0.42f));

  // ---- Header Bar ------------------------------------------------------------------------------
  c.DrawFrostedPanel(kHeaderX, kHeaderY, kHeaderW, kHeaderH, 0.88f);
  c.DrawPlate(kHeaderX + 14.0f, kHeaderY + 10.0f, 198.0f, 44.0f, "JUKEBOX", 24.0f, false);

  // Active preset pill badge.
  const std::string preset_text =
      std::string("PRESET: ") + PresetLabel(state_.config().preset);
  const bool non_retail = (state_.config().preset != jukebox::Preset::kRetailDefault);
  const float badge_w = std::clamp(c.MeasureText(13.0f, preset_text) + 26.0f, 136.0f, 238.0f);
  const float bx = kHeaderX + 228.0f;
  const float by = kHeaderY + 17.0f;
  dl->AddRectFilled(c.Pt(bx, by), c.Pt(bx + badge_w, by + 30.0f),
                    non_retail ? Col(48, 86, 132, 0.82f) : Col(32, 42, 58, 0.82f), 3.0f * c.s);
  dl->AddRect(c.Pt(bx, by), c.Pt(bx + badge_w, by + 30.0f),
              non_retail ? Col(190, 218, 250, 0.85f) : Col(140, 156, 178, 0.65f), 3.0f * c.s, 0,
              std::max(1.0f, c.s));
  c.DrawTextShadow(bx + 13.0f, by + 7.5f, 13.0f,
                   non_retail ? Col(246, 250, 255, 0.98f) : Col(210, 220, 236, 0.92f),
                   preset_text);

  // Now Playing readout, live seconds/duration timer, progress bar, and animated equalizer bars.
  const float np_x = kHeaderX + 492.0f;
  const float np_right = kHeaderX + kHeaderW - 62.0f;
  const float np_max_w = np_right - np_x;
  c.DrawTextShadow(np_x, kHeaderY + 8.0f, 11.5f,
                   now_playing_is_preview_ ? Col(255, 222, 138, 0.95f) : Col(168, 186, 210, 0.90f),
                   now_playing_is_preview_ ? "NOW PLAYING  [PREVIEW]" : "NOW PLAYING");
  if (have_now_playing_) {
    const std::string time_str = FormatNowPlayingTiming(now_playing_pos_sec_, now_playing_dur_sec_);
    const float tw = c.MeasureText(12.0f, time_str);
    c.DrawTextShadow(np_right - tw, kHeaderY + 7.5f, 12.0f, Col(214, 232, 255, 0.96f), time_str);
  }
  const std::string np_line = have_now_playing_
                                  ? ("[" + std::string(jukebox::GameDisplayName(now_playing_game_)) +
                                     "] " + now_playing_title_)
                                  : "Retail DOA4 BGM";
  c.DrawTextShadow(np_x, kHeaderY + 25.0f, 16.5f, Col(244, 248, 255, 0.98f),
                   c.FitText(16.5f, np_line, np_max_w));
  if (have_now_playing_) {
    const float bar_y = kHeaderY + 49.0f;
    const float bar_h = 4.5f;
    dl->AddRectFilled(c.Pt(np_x, bar_y), c.Pt(np_right, bar_y + bar_h), Col(10, 14, 22, 0.80f),
                      2.0f * c.s);
    if (now_playing_dur_sec_ > 0.5) {
      const float frac =
          static_cast<float>(std::clamp(now_playing_pos_sec_ / now_playing_dur_sec_, 0.0, 1.0));
      const float fill_w = np_max_w * frac;
      if (fill_w > 1.0f) {
        dl->AddRectFilledMultiColor(c.Pt(np_x, bar_y), c.Pt(np_x + fill_w, bar_y + bar_h),
                                    Col(104, 132, 252, 0.95f), Col(198, 224, 255, 0.98f),
                                    Col(198, 224, 255, 0.98f), Col(104, 132, 252, 0.95f));
      }
    }
    dl->AddRect(c.Pt(np_x, bar_y), c.Pt(np_right, bar_y + bar_h), Col(140, 162, 194, 0.45f),
                2.0f * c.s, 0, 1.0f);
  }
  c.DrawEqBars(kHeaderX + kHeaderW - 48.0f, kHeaderY + 20.0f, 32.0f, 24.0f, have_now_playing_,
               now_sec, false);

  // ---- Left Pane: Mode Rules & Settings --------------------------------------------------------
  c.DrawFrostedPanel(kLeftX, kLeftY, kLeftW, kLeftH, 0.86f);
  c.DrawTextShadow(kLeftX + 18.0f, kLeftY + 13.0f, 13.5f, Col(198, 214, 236, 0.95f),
                   "PLAYLIST & MODE RULES");
  dl->AddLine(c.Pt(kLeftX + 16.0f, kLeftY + 34.0f), c.Pt(kLeftX + kLeftW - 16.0f, kLeftY + 34.0f),
              Col(170, 190, 216, 0.35f), std::max(1.0f, c.s));

  const auto& cfg = state_.config();
  const auto left_value = [&](LeftRow r) -> std::string {
    switch (r) {
      case LeftRow::kPreset: return PresetLabel(cfg.preset);
      case LeftRow::kPlayOrder: return PlayOrderLabel(cfg.play_order);
      case LeftRow::kFightBgm: return VersusModeLabel(cfg.versus_mode);
      case LeftRow::kKeepCrashClub: return cfg.keep_crash_club ? "ON" : "OFF";
      case LeftRow::kKeepHaloStage: return cfg.keep_halo_stage ? "ON" : "OFF";
      case LeftRow::kStoryBgm: return StoryModeLabel(cfg.story_time_attack_mode);
      case LeftRow::kMainMenu: return SlotModeLabel(cfg.menu_slot.mode);
      case LeftRow::kOnlineMenu: return OnlineSlotModeLabel(cfg.online_slot.mode);
      case LeftRow::kSparring: return SlotModeLabel(cfg.sparring_slot.mode);
      case LeftRow::kReset:
        return state_.reset_armed() ? "Press A again to reset" : "Reset All Settings";
      case LeftRow::kCount: return {};
    }
    return {};
  };

  for (const LeftRowLayout& rl : kLeftRows) {
    if (rl.section_before) {
      c.DrawTextShadow(kLeftX + 18.0f, rl.y - 19.0f, 10.5f, Col(148, 172, 204, 0.88f),
                       rl.section_before);
      dl->AddLine(c.Pt(kLeftX + 18.0f, rl.y - 5.0f), c.Pt(kLeftX + kLeftW - 18.0f, rl.y - 5.0f),
                  Col(130, 152, 182, 0.28f), 1.0f);
    }

    const int ri = static_cast<int>(rl.row);
    const float rx = kLeftX + 12.0f;
    const float rw = kLeftW - 24.0f;
    const bool focused = (state_.pane() == Pane::kLeft && state_.left_row() == ri);
    const bool passive_selected = (state_.pane() == Pane::kRight && state_.left_row() == ri);
    const bool hovered = c.Hovered(rx, rl.y, rw, rl.h, mp);
    const bool is_reset_armed = (rl.row == LeftRow::kReset && state_.reset_armed());
    const bool is_cycling = (rl.row != LeftRow::kReset);

    if (focused) {
      c.DrawMetallicBlankBar(rx, rl.y, rw, rl.h, pulse, is_reset_armed);
    } else if (passive_selected) {
      dl->AddRectFilled(c.Pt(rx, rl.y), c.Pt(rx + rw, rl.y + rl.h), Col(92, 118, 152, 0.30f));
      dl->AddRect(c.Pt(rx, rl.y), c.Pt(rx + rw, rl.y + rl.h), Col(190, 210, 236, 0.55f), 0.0f, 0,
                  std::max(1.0f, c.s));
    } else if (hovered) {
      dl->AddRectFilled(c.Pt(rx, rl.y), c.Pt(rx + rw, rl.y + rl.h), Col(255, 255, 255, 0.08f));
    } else {
      dl->AddRectFilled(c.Pt(rx, rl.y), c.Pt(rx + rw, rl.y + rl.h), Col(10, 15, 24, 0.35f));
    }

    const ImU32 label_col = focused ? Col(18, 22, 30, 0.98f) : Col(232, 238, 248, 0.95f);
    const ImU32 val_col =
        focused ? Col(22, 34, 52, 0.98f) : (is_reset_armed ? Col(255, 214, 128, 0.98f) : Col(196, 216, 242, 0.96f));

    if (rl.row == LeftRow::kReset) {
      const std::string txt = state_.reset_armed() ? "Press A again to reset" : rl.label;
      const float tw = c.MeasureText(15.0f, txt);
      const float tx = rx + (rw - tw) * 0.5f;
      if (focused) {
        dl->AddText(c.font, c.FontPx(15.0f), c.Pt(tx, rl.y + 10.0f), label_col, txt.c_str());
      } else {
        c.DrawTextShadow(tx, rl.y + 10.0f, 15.0f,
                         is_reset_armed ? Col(255, 216, 132, 0.98f) : Col(224, 198, 198, 0.95f),
                         txt);
      }
    } else {
      const float val_zone_w = 194.0f;
      const float val_zone_x = rx + rw - val_zone_w - 8.0f;
      const float label_max_w = std::max(0.0f, (val_zone_x - (rx + 12.0f)) - 6.0f);
      const float text_y = (rl.h > 38.0f) ? (rl.y + 6.0f) : (rl.y + 9.0f);
      const std::string label_disp = c.FitText(14.5f, rl.label, label_max_w);
      if (focused) {
        dl->AddText(c.font, c.FontPx(14.5f), c.Pt(rx + 12.0f, text_y), label_col,
                    label_disp.c_str());
      } else {
        c.DrawTextShadow(rx + 12.0f, text_y, 14.5f, label_col, label_disp);
      }

      const std::string val = left_value(rl.row);
      const float val_fit_w = val_zone_w - 36.0f;
      const std::string val_disp = c.FitText(14.0f, val, val_fit_w);
      const float vw_txt = c.MeasureText(14.0f, val_disp);
      const float vx_txt = val_zone_x + (val_zone_w - vw_txt) * 0.5f;
      if (focused) {
        dl->AddText(c.font, c.FontPx(14.0f), c.Pt(vx_txt, text_y), val_col, val_disp.c_str());
      } else {
        c.DrawTextShadow(vx_txt, text_y, 14.0f, val_col, val_disp);
      }

      if (is_cycling) {
        const ImU32 chev_col = focused ? Col(28, 38, 54, 0.95f) : Col(190, 210, 236, 0.72f);
        const float chev_a = focused ? arrow_blink : (hovered ? 0.95f : 0.48f);
        c.DrawChevron(val_zone_x + 10.0f, rl.y + rl.h * 0.5f, 5.5f, false, chev_col, chev_a);
        c.DrawChevron(val_zone_x + val_zone_w - 10.0f, rl.y + rl.h * 0.5f, 5.5f, true, chev_col,
                      chev_a);
      }

      if (rl.row == LeftRow::kMainMenu || rl.row == LeftRow::kOnlineMenu ||
          rl.row == LeftRow::kSparring) {
        const SlotConfig& slot = (rl.row == LeftRow::kMainMenu)     ? cfg.menu_slot
                                 : (rl.row == LeftRow::kOnlineMenu) ? cfg.online_slot
                                                                    : cfg.sparring_slot;
        const std::string sub =
            (slot.mode == SlotMode::kPinned) ? ("Pinned: " + FormatSlotSummary(state_, slot))
            : (rl.row == LeftRow::kMainMenu) ? "Main Menu, Settings & Character Select"
            : (rl.row == LeftRow::kOnlineMenu)
                ? "DOA Online menus & lobby rooms"
                : "Free Training & Sparring";
        const ImU32 sub_col = focused ? Col(52, 66, 86, 0.90f) : Col(148, 166, 190, 0.85f);
        dl->AddText(c.font, c.FontPx(11.0f), c.Pt(rx + 12.0f, rl.y + 24.0f), sub_col,
                    c.FitText(11.0f, sub, label_max_w).c_str());
      }
    }

    if (left_click && hovered) {
      int dir = 0;
      if (is_cycling) {
        const float val_zone_w = 194.0f;
        const float val_zone_x = rx + rw - val_zone_w - 8.0f;
        if (mp.x >= c.Px(val_zone_x) && mp.x <= c.Px(val_zone_x + 28.0f)) dir = -1;
        else if (mp.x >= c.Px(val_zone_x + val_zone_w - 28.0f) &&
                 mp.x <= c.Px(val_zone_x + val_zone_w)) {
          dir = 1;
        }
      }
      ApplyStepResult(state_.ClickLeftRow(ri, dir));
      if (close_posted_) {
        ImGui::End();
        return;
      }
    }
  }

  // ---- Right Pane: Series Tabs & Song Pool -----------------------------------------------------
  c.DrawFrostedPanel(kRightX, kRightY, kRightW, kRightH, 0.86f);
  const PromptGlyphs glyphs = GlyphsForStyle(prompts::Running());

  // 4 Game tabs across top with flanking LB / RB shoulder caps.
  const float tabs_y = kRightY + 12.0f;
  const float tabs_h = 36.0f;
  const float tab_area_x = kRightX + 52.0f;
  const float tab_area_w = kRightW - 104.0f;
  const float tab_gap = 8.0f;
  const float tab_w = (tab_area_w - tab_gap * 3.0f) / 4.0f;

  // Compact LB / RB caps flanking tabs.
  dl->AddRectFilled(c.Pt(kRightX + 14.0f, tabs_y + 7.0f), c.Pt(kRightX + 44.0f, tabs_y + 29.0f),
                    Col(224, 232, 244, 0.88f), 3.0f * c.s);
  dl->AddText(c.font, c.FontPx(12.0f), c.Pt(kRightX + 20.0f, tabs_y + 11.0f),
              Col(20, 24, 32, 0.98f), glyphs.lb);
  if (left_click && c.Hovered(kRightX + 12.0f, tabs_y, 34.0f, tabs_h, mp)) {
    ApplyStepResult(state_.HandleAction(Action::kTabPrev));
  }
  dl->AddRectFilled(c.Pt(kRightX + kRightW - 44.0f, tabs_y + 7.0f),
                    c.Pt(kRightX + kRightW - 14.0f, tabs_y + 29.0f), Col(224, 232, 244, 0.88f),
                    3.0f * c.s);
  dl->AddText(c.font, c.FontPx(12.0f), c.Pt(kRightX + kRightW - 38.0f, tabs_y + 11.0f),
              Col(20, 24, 32, 0.98f), glyphs.rb);
  if (left_click && c.Hovered(kRightX + kRightW - 46.0f, tabs_y, 34.0f, tabs_h, mp)) {
    ApplyStepResult(state_.HandleAction(Action::kTabNext));
  }

  for (int i = 0; i < static_cast<int>(Game::kCount); ++i) {
    const Game g = static_cast<Game>(i);
    const float tx = tab_area_x + i * (tab_w + tab_gap);
    const bool active = (state_.active_tab() == g);
    const bool hovered = c.Hovered(tx, tabs_y, tab_w, tabs_h, mp);
    if (active) {
      c.DrawPlate(tx, tabs_y, tab_w, tabs_h, jukebox::GameDisplayName(g), 15.5f, false);
    } else {
      dl->AddRectFilled(c.Pt(tx, tabs_y), c.Pt(tx + tab_w, tabs_y + tabs_h),
                        hovered ? Col(56, 72, 96, 0.82f) : Col(24, 34, 48, 0.78f));
      dl->AddRect(c.Pt(tx, tabs_y), c.Pt(tx + tab_w, tabs_y + tabs_h),
                  Col(120, 140, 168, 0.48f), 0.0f, 0, std::max(1.0f, c.s));
      const char* nm = jukebox::GameDisplayName(g);
      const float tw = c.MeasureText(14.5f, nm);
      c.DrawTextShadow(tx + (tab_w - tw) * 0.5f, tabs_y + 9.0f, 14.5f,
                       Col(200, 214, 232, 0.88f), nm);
    }
    if (left_click && hovered) {
      state_.SelectTab(g);
    }
  }

  float content_y = tabs_y + tabs_h + 10.0f;

  // Track Picker sub-mode banner.
  if (state_.picker_target() != PickerTarget::kNone) {
    const char* target_name = (state_.picker_target() == PickerTarget::kMainMenu)   ? "Main Menu"
                              : (state_.picker_target() == PickerTarget::kOnlineMenu) ? "DOA Online"
                                                                                      : "Sparring";
    const std::string banner =
        std::string("Select a track for ") + target_name + "  (A: Assign, X: Preview, B: Cancel)";
    dl->AddRectFilled(c.Pt(kRightX + 14.0f, content_y),
                      c.Pt(kRightX + kRightW - 14.0f, content_y + 30.0f),
                      Col(62, 108, 164, 0.88f));
    dl->AddRect(c.Pt(kRightX + 14.0f, content_y),
                c.Pt(kRightX + kRightW - 14.0f, content_y + 30.0f), Col(214, 234, 255, 0.90f),
                0.0f, 0, std::max(1.0f, c.s));
    c.DrawTextShadow(kRightX + 26.0f, content_y + 6.5f, 13.5f, Col(250, 252, 255, 0.98f), banner);
    content_y += 38.0f;
  }

  // Sub-header bar: Include <Game> in Pool + active count + batch actions.
  const Game cur_game = state_.active_tab();
  const char* game_name = jukebox::GameDisplayName(cur_game);
  const bool game_on = state_.config().enabled_games[static_cast<size_t>(cur_game)];
  const size_t imported = state_.ImportedCount(cur_game);
  const size_t active_cnt = state_.ActiveCount(cur_game);

  const float sub_h = 34.0f;
  dl->AddRectFilled(c.Pt(kRightX + 14.0f, content_y),
                    c.Pt(kRightX + kRightW - 14.0f, content_y + sub_h), Col(12, 18, 28, 0.72f));
  dl->AddRect(c.Pt(kRightX + 14.0f, content_y),
              c.Pt(kRightX + kRightW - 14.0f, content_y + sub_h), Col(140, 162, 190, 0.35f), 0.0f,
              0, 1.0f);

  const std::string inc_label =
      "Include " + std::string(game_name) + " in Pool: " + (game_on ? "ON" : "OFF");
  const float inc_w = c.MeasureText(13.0f, inc_label) + 20.0f;
  const bool inc_hov = c.Hovered(kRightX + 20.0f, content_y + 4.0f, inc_w, 26.0f, mp);
  dl->AddRectFilled(c.Pt(kRightX + 20.0f, content_y + 4.0f),
                    c.Pt(kRightX + 20.0f + inc_w, content_y + 30.0f),
                    game_on ? (inc_hov ? Col(64, 118, 86, 0.92f) : Col(44, 92, 66, 0.85f))
                            : (inc_hov ? Col(82, 56, 60, 0.92f) : Col(58, 42, 46, 0.82f)),
                    3.0f * c.s);
  dl->AddRect(c.Pt(kRightX + 20.0f, content_y + 4.0f),
              c.Pt(kRightX + 20.0f + inc_w, content_y + 30.0f),
              game_on ? Col(152, 224, 178, 0.78f) : Col(198, 138, 144, 0.60f), 3.0f * c.s, 0,
              1.0f);
  c.DrawTextShadow(kRightX + 30.0f, content_y + 9.0f, 13.0f, Col(244, 248, 255, 0.98f), inc_label);
  if (left_click && inc_hov) {
    ApplyStepResult(state_.ToggleCurrentGameEnabled());
  }

  const std::string cnt_str = "(" + std::to_string(active_cnt) + " / " + std::to_string(imported) +
                              " active)";
  c.DrawTextShadow(kRightX + 28.0f + inc_w, content_y + 9.5f, 12.5f, Col(184, 200, 222, 0.92f),
                   cnt_str);

  // Quick batch buttons: All | Battle Defaults | None.
  struct BatchBtn {
    Batch b;
    const char* label;
    float w;
  };
  constexpr std::array<BatchBtn, 3> kBatches = {{
      {Batch::kAll, "All", 46.0f},
      {Batch::kBattleDefaults, "Battle Defaults", 112.0f},
      {Batch::kNone, "None", 54.0f},
  }};
  float bx_r = kRightX + kRightW - 22.0f;
  for (int i = 2; i >= 0; --i) {
    const auto& bb = kBatches[size_t(i)];
    bx_r -= bb.w;
    const bool hov = c.Hovered(bx_r, content_y + 5.0f, bb.w, 24.0f, mp);
    const bool enabled = imported > 0;
    dl->AddRectFilled(c.Pt(bx_r, content_y + 5.0f), c.Pt(bx_r + bb.w, content_y + 29.0f),
                      enabled ? (hov ? Col(82, 108, 142, 0.92f) : Col(38, 52, 72, 0.88f))
                              : Col(28, 34, 44, 0.45f),
                      3.0f * c.s);
    dl->AddRect(c.Pt(bx_r, content_y + 5.0f), c.Pt(bx_r + bb.w, content_y + 29.0f),
                enabled ? Col(176, 198, 224, 0.58f) : Col(96, 108, 126, 0.30f), 3.0f * c.s, 0,
                1.0f);
    const float lw = c.MeasureText(12.0f, bb.label);
    dl->AddText(c.font, c.FontPx(12.0f), c.Pt(bx_r + (bb.w - lw) * 0.5f, content_y + 9.5f),
                enabled ? Col(238, 244, 255, 0.95f) : Col(140, 150, 166, 0.55f), bb.label);
    if (enabled && left_click && hov) {
      ApplyStepResult(state_.ApplyBatch(bb.b));
    }
    bx_r -= 6.0f;
  }

  content_y += sub_h + 8.0f;

  // Scrollable Track List.
  const float list_x = kRightX + 14.0f;
  const float list_w = kRightW - 28.0f;
  const float list_h = (kRightY + kRightH - 12.0f) - content_y;
  const auto tracks = state_.TracksFor(cur_game);

  if (imported == 0) {
    dl->AddRectFilled(c.Pt(list_x, content_y), c.Pt(list_x + list_w, content_y + list_h),
                      Col(10, 14, 22, 0.40f));
    const std::string line1 =
        "No " + std::string(game_name) + " tracks imported yet.";
    const std::string line2 = "Import from Esc -> Extras.";
    const float w1 = c.MeasureText(18.0f, line1);
    const float w2 = c.MeasureText(14.5f, line2);
    c.DrawTextShadow(list_x + (list_w - w1) * 0.5f, content_y + list_h * 0.42f, 18.0f,
                     Col(228, 236, 248, 0.92f), line1);
    c.DrawTextShadow(list_x + (list_w - w2) * 0.5f, content_y + list_h * 0.42f + 28.0f, 14.5f,
                     Col(174, 192, 218, 0.85f), line2);
  } else {
    const size_t gi = static_cast<size_t>(cur_game);
    const int focus_idx = state_.right_cursor(cur_game);
    const float total_h = static_cast<float>(tracks.size()) * kTrackRowH;
    const float max_scroll = std::max(0.0f, total_h - list_h);

    if (last_focused_track_[gi] != focus_idx) {
      last_focused_track_[gi] = focus_idx;
      EnsureScrollVisible(focus_idx, list_h, kTrackRowH);
    }
    if (c.Hovered(list_x, content_y, list_w, list_h, mp) && std::fabs(mouse_wheel) > 0.01f) {
      scroll_target_y_[gi] -= mouse_wheel * kTrackRowH * 2.2f;
    }
    scroll_target_y_[gi] = std::clamp(scroll_target_y_[gi], 0.0f, max_scroll);
    scroll_y_[gi] += (scroll_target_y_[gi] - scroll_y_[gi]) * 0.28f;
    if (std::fabs(scroll_target_y_[gi] - scroll_y_[gi]) < 0.5f) {
      scroll_y_[gi] = scroll_target_y_[gi];
    }

    const float bar_w = (max_scroll > 0.5f) ? 8.0f : 0.0f;
    const float row_w = list_w - (bar_w > 0.0f ? (bar_w + 6.0f) : 0.0f);

    dl->PushClipRect(c.Pt(list_x, content_y), c.Pt(list_x + list_w, content_y + list_h), true);
    for (int i = 0; i < static_cast<int>(tracks.size()); ++i) {
      const float ry = content_y + i * kTrackRowH - scroll_y_[gi];
      if (ry + kTrackRowH < content_y - 2.0f || ry > content_y + list_h + 2.0f) continue;

      const TrackInfo& t = tracks[static_cast<size_t>(i)];
      const bool focused = (state_.pane() == Pane::kRight && focus_idx == i);
      const bool hovered = c.Hovered(list_x, std::max(ry, content_y), row_w,
                                     std::min(ry + kTrackRowH, content_y + list_h) -
                                         std::max(ry, content_y),
                                     mp);
      const bool checked = t.available && jukebox::IsTrackEnabled(cfg, t);
      const bool is_playing = (have_now_playing_ && now_playing_id_ == t.id);

      if (focused) {
        c.DrawMetallicBlankBar(list_x, ry + 1.0f, row_w, kTrackRowH - 2.0f, pulse, false);
      } else if (hovered) {
        dl->AddRectFilled(c.Pt(list_x, ry + 1.0f), c.Pt(list_x + row_w, ry + kTrackRowH - 1.0f),
                          Col(255, 255, 255, 0.09f));
      } else if ((i & 1) == 0) {
        dl->AddRectFilled(c.Pt(list_x, ry + 1.0f), c.Pt(list_x + row_w, ry + kTrackRowH - 1.0f),
                          Col(255, 255, 255, 0.03f));
      }

      // Checkbox (or selection dot when in Track Picker sub-mode).
      const float cbx = list_x + 12.0f;
      const float cby = ry + (kTrackRowH - 18.0f) * 0.5f;
      if (state_.picker_target() != PickerTarget::kNone) {
        const ImVec2 dot = c.Pt(cbx + 9.0f, ry + kTrackRowH * 0.5f);
        dl->AddCircle(dot, 6.0f * c.s,
                      focused ? Col(24, 34, 52, 0.90f) : Col(190, 212, 238, 0.72f), 16,
                      std::max(1.0f, 1.3f * c.s));
        if (focused) dl->AddCircleFilled(dot, 3.0f * c.s, Col(24, 34, 52, 0.92f), 12);
      } else {
        const float dim = (game_on && t.available) ? 1.0f : 0.48f;
        dl->AddRectFilled(c.Pt(cbx, cby), c.Pt(cbx + 18.0f, cby + 18.0f),
                          focused ? Col(26, 36, 54, 0.92f * dim) : Col(16, 22, 34, 0.88f * dim),
                          2.0f * c.s);
        dl->AddRect(c.Pt(cbx, cby), c.Pt(cbx + 18.0f, cby + 18.0f),
                    focused ? Col(24, 32, 46, 0.95f) : Col(190, 208, 232, 0.72f * dim), 2.0f * c.s,
                    0, std::max(1.0f, 1.2f * c.s));
        if (checked) {
          const ImU32 ck = focused ? Col(244, 248, 255, 0.98f) : Col(186, 228, 255, 0.98f);
          dl->AddLine(c.Pt(cbx + 3.5f, cby + 9.5f), c.Pt(cbx + 7.5f, cby + 14.0f), ck,
                      std::max(1.8f, 2.2f * c.s));
          dl->AddLine(c.Pt(cbx + 7.5f, cby + 14.0f), c.Pt(cbx + 14.5f, cby + 4.5f), ck,
                      std::max(1.8f, 2.2f * c.s));
        }
      }

      // Reserve right space for playing bars + duration readout + optional category pill.
      float right_cursor = list_x + row_w - (is_playing ? 38.0f : 12.0f);
      const double row_dur_sec =
          is_playing && now_playing_dur_sec_ > 0.5
              ? now_playing_dur_sec_
              : ((t.sample_rate > 0u && t.total_frames > 0u)
                     ? static_cast<double>(t.total_frames) / static_cast<double>(t.sample_rate)
                     : 0.0);
      const std::string dur_txt =
          FormatRowTiming(is_playing ? now_playing_pos_sec_ : 0.0, row_dur_sec, is_playing);
      float dur_x = 0.0f;
      if (!dur_txt.empty()) {
        const float dw = c.MeasureText(12.0f, dur_txt);
        dur_x = right_cursor - dw;
        right_cursor = dur_x - 10.0f;
      }

      const bool show_cat = !IsBattleCategory(t.category);
      float cat_w = 0.0f;
      float cat_x = 0.0f;
      if (show_cat) {
        cat_w = c.MeasureText(11.0f, t.category) + 14.0f;
        cat_x = right_cursor - cat_w;
        right_cursor = cat_x - 8.0f;
      }

      const float title_x = list_x + 42.0f;
      const float title_max_w = std::max(0.0f, right_cursor - title_x);
      const ImU32 title_col =
          focused ? (t.available ? Col(18, 22, 30, 0.98f) : Col(76, 82, 94, 0.85f))
                  : (t.available ? (checked || state_.picker_target() != PickerTarget::kNone
                                        ? Col(242, 246, 252, 0.96f)
                                        : Col(176, 188, 206, 0.84f))
                                 : Col(128, 138, 152, 0.55f));
      const ImU32 sub_col = focused ? Col(58, 70, 88, 0.90f) : Col(148, 166, 190, 0.80f);
      const std::string title_disp = c.FitText(14.5f, t.title, title_max_w);
      if (focused) {
        dl->AddText(c.font, c.FontPx(14.5f), c.Pt(title_x, ry + 5.0f), title_col,
                    title_disp.c_str());
      } else {
        c.DrawTextShadow(title_x, ry + 5.0f, 14.5f, title_col, title_disp);
      }
      if (!t.subtitle.empty()) {
        dl->AddText(c.font, c.FontPx(11.0f), c.Pt(title_x, ry + 23.0f), sub_col,
                    c.FitText(11.0f, t.subtitle, title_max_w).c_str());
      }

      if (show_cat) {
        const float cat_y = ry + 11.0f;
        dl->AddRectFilled(c.Pt(cat_x, cat_y), c.Pt(cat_x + cat_w, cat_y + 20.0f),
                          focused ? Col(28, 42, 62, 0.22f) : Col(76, 98, 128, 0.52f),
                          3.0f * c.s);
        dl->AddRect(c.Pt(cat_x, cat_y), c.Pt(cat_x + cat_w, cat_y + 20.0f),
                    focused ? Col(28, 42, 62, 0.55f) : Col(168, 192, 224, 0.45f), 3.0f * c.s, 0,
                    1.0f);
        dl->AddText(c.font, c.FontPx(11.0f), c.Pt(cat_x + 7.0f, cat_y + 3.5f),
                    focused ? Col(22, 34, 52, 0.94f) : Col(218, 232, 248, 0.92f),
                    t.category.c_str());
      }

      if (!dur_txt.empty()) {
        const ImU32 dur_col =
            focused ? (is_playing ? Col(24, 48, 118, 0.98f) : Col(48, 62, 82, 0.90f))
                    : (is_playing ? Col(198, 226, 255, 0.98f) : Col(164, 182, 206, 0.85f));
        dl->AddText(c.font, c.FontPx(12.0f), c.Pt(dur_x, ry + 14.0f), dur_col, dur_txt.c_str());
      }

      if (is_playing) {
        c.DrawEqBars(list_x + row_w - 30.0f, ry + 11.0f, 20.0f, 18.0f, true, now_sec, focused);
      }

      if (hovered && (left_click || right_click)) {
        ApplyStepResult(state_.ClickRightTrack(i, /*right_click_preview=*/right_click));
        if (close_posted_) {
          dl->PopClipRect();
          ImGui::End();
          return;
        }
      }
    }
    dl->PopClipRect();

    // Subtle metallic scrollbar thumb.
    if (max_scroll > 0.5f) {
      const float sb_x = list_x + list_w - bar_w;
      dl->AddRectFilled(c.Pt(sb_x, content_y), c.Pt(sb_x + bar_w, content_y + list_h),
                        Col(10, 14, 22, 0.52f), 3.0f * c.s);
      const float thumb_h = std::max(28.0f, list_h * (list_h / total_h));
      const float thumb_y = content_y + (list_h - thumb_h) * (scroll_y_[gi] / max_scroll);
      dl->AddRectFilled(c.Pt(sb_x + 1.0f, thumb_y), c.Pt(sb_x + bar_w - 1.0f, thumb_y + thumb_h),
                        Col(198, 214, 236, 0.78f), 3.0f * c.s);
    }
  }

  // ---- Footer Prompt Bar -----------------------------------------------------------------------
  c.DrawFrostedPanel(kFooterX, kFooterY, kFooterW, kFooterH, 0.88f);
  const float cy = kFooterY + kFooterH * 0.5f;
  float px = kFooterX + 20.0f;
  const bool white = glyphs.white_discs;
  auto draw_back_prompt = [&](const char* label) {
    const float start_x = px;
    const float w = DrawGlyphCap(c, px, cy, glyphs.b, true, glyphs.col_b, white, label);
    const float hit_w = std::max(0.0f, w - 12.0f);
    const bool hov = c.Hovered(start_x - 4.0f, kFooterY + 5.0f, hit_w + 8.0f, kFooterH - 10.0f, mp);
    if (hov) {
      dl->AddRect(c.Pt(start_x - 4.0f, kFooterY + 5.0f),
                  c.Pt(start_x + hit_w + 4.0f, kFooterY + kFooterH - 5.0f),
                  Col(214, 232, 255, 0.65f), 4.0f * c.s, 0, 1.0f);
    }
    if (left_click && hov) {
      ApplyStepResult(state_.HandleAction(Action::kCancel));
    }
    px += w;
  };
  if (state_.picker_target() != PickerTarget::kNone) {
    px += DrawGlyphCap(c, px, cy, glyphs.a, true, glyphs.col_a, white, "Assign");
    px += DrawGlyphCap(c, px, cy, glyphs.x, true, glyphs.col_x, white, "Preview");
    px += DrawGlyphCap(c, px, cy, glyphs.lb, false, 0, true, "Prev Tab");
    px += DrawGlyphCap(c, px, cy, glyphs.rb, false, 0, true, "Next Tab");
    draw_back_prompt("Cancel Picker");
  } else if (state_.pane() == Pane::kRight) {
    px += DrawGlyphCap(c, px, cy, glyphs.a, true, glyphs.col_a, white, "Toggle Track");
    px += DrawGlyphCap(c, px, cy, glyphs.x, true, glyphs.col_x, white, "Preview");
    px += DrawGlyphCap(c, px, cy, glyphs.y, true, glyphs.col_y, white, "Pool ON/OFF");
    px += DrawGlyphCap(c, px, cy, glyphs.lb, false, 0, true, "Prev Tab");
    px += DrawGlyphCap(c, px, cy, glyphs.rb, false, 0, true, "Next Tab");
    px += DrawGlyphCap(c, px, cy, glyphs.lt, false, 0, true, "Switch Pane");
    draw_back_prompt("Save & Close");
  } else {
    px += DrawGlyphCap(c, px, cy, glyphs.a, true, glyphs.col_a, white, "Select");
    if (!state_.previewing_track_id().empty()) {
      px += DrawGlyphCap(c, px, cy, glyphs.x, true, glyphs.col_x, white, "Stop Preview");
    }
    px += DrawGlyphCap(c, px, cy, glyphs.y, true, glyphs.col_y, white, "Pool ON/OFF");
    px += DrawGlyphCap(c, px, cy, glyphs.lb, false, 0, true, "Prev Tab");
    px += DrawGlyphCap(c, px, cy, glyphs.rb, false, 0, true, "Next Tab");
    px += DrawGlyphCap(c, px, cy, glyphs.rt, false, 0, true, "Track List");
    draw_back_prompt("Save & Close");
  }

  if (!status_flash_.empty() && now_sec < status_flash_until_) {
    const float sw = c.MeasureText(13.0f, status_flash_);
    c.DrawTextShadow(kFooterX + kFooterW - sw - 20.0f, cy - 7.0f, 13.0f,
                     Col(255, 228, 152, 0.98f), status_flash_);
  }

  ImGui::End();
}

}  // namespace doa4::jukebox_ui
