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
#include <vector>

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

// Unified 1280x720 virtual grid (authentic DOA4 generous safe margins).
constexpr float kFrameX = 56.0f;
constexpr float kFrameW = 1168.0f;

constexpr float kHeaderY = 30.0f;
constexpr float kHeaderH = 66.0f;

constexpr float kBodyY = 112.0f;
constexpr float kBodyH = 524.0f;

constexpr float kFooterY = 650.0f;
constexpr float kFooterH = 42.0f;

constexpr float kTrackRowH = 48.0f;

constexpr double kTwoPi = 6.283185307179586;
constexpr int64_t kStaleSettingsRowMs = 150;

ImFont* g_settings_label_font = nullptr;  // Native 720p 1x-oversampled YuGothB for Settings row 6
ImFont* g_ui_regular_font = nullptr;      // Crisp Segoe UI Semibold for Jukebox body & track rows
ImFont* g_ui_bold_font = nullptr;         // Crisp Segoe UI Bold for Jukebox headers & tabs

int64_t OverlayNowMs() noexcept {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

ImU32 Col(uint8_t r, uint8_t g, uint8_t b, float a = 1.0f) {
  const int ai = std::clamp(static_cast<int>(std::lround(a * 255.0f)), 0, 255);
  return IM_COL32(r, g, b, ai);
}

struct ModeRowSpec {
  ModeRow row;
  const char* label;
  const char* help_title;
  const char* help_body;
  bool divider_before;
};

constexpr std::array<ModeRowSpec, 7> kModeRows = {{
    {ModeRow::kPreset, "Preset", "QUICK PRESET",
     "Quickly switch between retail DOA4 rules, a single series soundtrack, or all imported "
     "games combined. Any manual track edit switches this to Custom.",
     false},
    {ModeRow::kPlayOrder, "Play Order", "PLAY ORDER",
     "Choose whether your Jukebox playlist advances sequentially (In Order) or draws from a "
     "no-repeat shuffle bag (Shuffle) across matches.",
     false},
    {ModeRow::kFightBgm, "Versus & Online", "VERSUS & ONLINE FIGHTS",
     "Controls battle BGM in Versus, DOA Online, Survival, Team Battle, Watch, and Replays. "
     "Online playback stays client-side so each player hears their own music.",
     true},
    {ModeRow::kStoryBgm, "Story & Time Attack", "STORY & TIME ATTACK",
     "Choose whether Story and Time Attack keep DOA4's original character-driven themes or "
     "play from your active Jukebox playlist.",
     false},
    {ModeRow::kKeepCrashClub, "Keep Crash Club BGM", "CRASH CLUB EXCEPTION",
     "When ON, fighting on Crash Club preserves DOA4's stage-specific club remixes even while "
     "playlist mode is active.",
     false},
    {ModeRow::kKeepHaloStage, "Keep Nassau Station (Halo)", "NASSAU STATION EXCEPTION",
     "When ON, fighting on Nassau Station keeps the Halo theme (Spartan-458) even while "
     "playlist mode is active.",
     false},
    {ModeRow::kReset, "Reset to Retail Defaults", "RESET TO RETAIL DEFAULTS",
     "Restores every mode rule, screen track slot, and playlist toggle back to retail DOA4 "
     "behavior. Imported music files on disk are not deleted.",
     true},
}};

struct ScreenRowSpec {
  ScreenRow row;
  const char* title;
  const char* subtitle;
  const char* detail_body;
  bool inherits_main;
};

constexpr std::array<ScreenRowSpec, 4> kScreenRows = {{
    {ScreenRow::kMainMenu, "Main Menu", "Main Menu & Settings",
     "Plays across DOA4's offline Main Menu, sub-menus, and Settings screens. Leave on Retail "
     "Default to keep DOA4's original menu theme, or assign any track.",
     false},
    {ScreenRow::kCharSelect, "Character Select", "Fighter & Stage Select (offline & online)",
     "Plays when choosing fighters and stages in both offline modes and DOA Online. When set to "
     "Same as Main Menu, music continues uninterrupted from Main Menu.",
     true},
    {ScreenRow::kOnlineMenu, "DOA Online", "Online menus & lobby rooms",
     "Plays inside DOA Online menus and lobby rooms. When set to Same as Main Menu, matches "
     "retail DOA4 behavior where offline and online menus share one theme.",
     true},
    {ScreenRow::kSparring, "Sparring", "Free Training & Sparring",
     "Plays during Free Training and Sparring sessions. Nassau Station retains the Halo theme "
     "when its stage exception is enabled.",
     false},
}};

struct Canvas {
  ImDrawList* dl = nullptr;
  float ox = 0.0f;
  float oy = 0.0f;
  float sx = 1.0f;
  float sy = 1.0f;
  float s = 1.0f;
  ImFont* reg = nullptr;
  ImFont* bold = nullptr;

  ImVec2 Pt(float vx, float vy) const { return ImVec2(ox + vx * sx, oy + vy * sy); }
  float Px(float vx) const { return ox + vx * sx; }
  float Py(float vy) const { return oy + vy * sy; }
  float W(float vw) const { return vw * sx; }
  float H(float vh) const { return vh * sy; }
  float FontPx(float v) const { return std::max(10.0f, v * s); }

  bool Hovered(float vx, float vy, float vw, float vh, const ImVec2& mp) const {
    return mp.x >= Px(vx) && mp.x <= Px(vx + vw) && mp.y >= Py(vy) && mp.y <= Py(vy + vh);
  }

  // Authentic DOA4 Xbox 360 translucent frosted silver-graphite glass panel with double chrome frame.
  void DrawGlassPanel(float vx, float vy, float vw, float vh, float bg_alpha = 0.80f) const {
    const float x0 = std::floor(Px(vx));
    const float y0 = std::floor(Py(vy));
    const float x1 = std::ceil(Px(vx + vw));
    const float y1 = std::ceil(Py(vy + vh));
    const float b = std::max(1.2f, 1.5f * s);

    // Subtle soft ambient drop shadow.
    dl->AddRectFilled(ImVec2(x0 + 3.0f * s, y0 + 3.0f * s),
                      ImVec2(x1 + 3.0f * s, y1 + 3.0f * s), Col(4, 6, 10, 0.36f));

    // Neutral cool-silver/charcoal frosted glass gradient (never muddy navy).
    dl->AddRectFilledMultiColor(ImVec2(x0, y0), ImVec2(x1, y1), Col(34, 39, 50, bg_alpha),
                                Col(34, 39, 50, bg_alpha), Col(20, 24, 33, bg_alpha + 0.06f),
                                Col(20, 24, 33, bg_alpha + 0.06f));

    // Soft top translucent glass sheen band.
    const float sheen_h = std::min((y1 - y0) * 0.22f, 26.0f * sy);
    dl->AddRectFilledMultiColor(ImVec2(x0 + b, y0 + b), ImVec2(x1 - b, y0 + b + sheen_h),
                                Col(255, 255, 255, 0.08f), Col(255, 255, 255, 0.08f),
                                Col(255, 255, 255, 0.0f), Col(255, 255, 255, 0.0f));

    // Signature DOA4 double hairline chrome border.
    dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), Col(232, 238, 248, 0.72f), 0.0f, 0, b);
    dl->AddRect(ImVec2(x0 + b, y0 + b), ImVec2(x1 - b, y1 - b), Col(10, 12, 18, 0.72f), 0.0f, 0,
                std::max(1.0f, s));
    dl->AddLine(ImVec2(x0 + b * 2.0f, y0 + b * 2.0f), ImVec2(x1 - b * 2.0f, y0 + b * 2.0f),
                Col(255, 255, 255, 0.18f), 1.0f);
  }

  // DOA4 frosted pearl-white focused row with signature pulsing #6873FC cobalt-blue aura.
  void DrawFocusBar(float vx, float vy, float vw, float vh, float pulse,
                    bool warn_tint = false) const {
    const float x0 = std::floor(Px(vx));
    const float y0 = std::floor(Py(vy));
    const float x1 = std::ceil(Px(vx + vw));
    const float y1 = std::ceil(Py(vy + vh));
    const float ym = y0 + (y1 - y0) * 0.50f;
    const float p = std::clamp(pulse, 0.65f, 1.0f);

    // Outer breathing DOA4 cobalt-blue (or amber warning) halo.
    const ImU32 halo_outer =
        warn_tint ? Col(248, 178, 72, 0.22f * p) : Col(104, 115, 252, 0.28f * p);
    const ImU32 halo_inner =
        warn_tint ? Col(255, 204, 108, 0.56f * p) : Col(118, 134, 255, 0.62f * p);
    const float pad2 = std::max(3.0f, 3.5f * s);
    const float pad1 = std::max(1.5f, 1.8f * s);
    dl->AddRect(ImVec2(x0 - pad2, y0 - pad2), ImVec2(x1 + pad2, y1 + pad2), halo_outer, 0.0f, 0,
                std::max(2.0f, 2.5f * s));
    dl->AddRect(ImVec2(x0 - pad1, y0 - pad1), ImVec2(x1 + pad1, y1 + pad1), halo_inner, 0.0f, 0,
                std::max(1.4f, 1.6f * s));

    // Luminous frosted pearl-white metallic plate.
    if (warn_tint) {
      dl->AddRectFilledMultiColor(ImVec2(x0, y0), ImVec2(x1, ym), Col(255, 238, 206, 0.96f),
                                  Col(255, 238, 206, 0.96f), Col(255, 248, 232, 0.98f),
                                  Col(255, 248, 232, 0.98f));
      dl->AddRectFilledMultiColor(ImVec2(x0, ym), ImVec2(x1, y1), Col(242, 214, 164, 0.95f),
                                  Col(242, 214, 164, 0.95f), Col(218, 184, 128, 0.94f),
                                  Col(218, 184, 128, 0.94f));
    } else {
      dl->AddRectFilledMultiColor(ImVec2(x0, y0), ImVec2(x1, ym), Col(244, 247, 253, 0.95f),
                                  Col(244, 247, 253, 0.95f), Col(255, 255, 255, 0.98f),
                                  Col(255, 255, 255, 0.98f));
      dl->AddRectFilledMultiColor(ImVec2(x0, ym), ImVec2(x1, y1), Col(226, 233, 244, 0.96f),
                                  Col(226, 233, 244, 0.96f), Col(198, 208, 224, 0.94f),
                                  Col(198, 208, 224, 0.94f));
    }

    // Crisp cobalt-blue left accent bar.
    const float accent_w = std::max(3.0f, 4.0f * sx);
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + accent_w, y1),
                      warn_tint ? Col(224, 146, 36, 0.98f) : Col(92, 108, 250, 0.98f));

    // Subtle specular top bevel + crisp border.
    dl->AddLine(ImVec2(x0 + accent_w, y0 + 1.0f), ImVec2(x1 - 1.0f, y0 + 1.0f),
                Col(255, 255, 255, 0.90f), 1.0f);
    dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), Col(255, 255, 255, 0.92f), 0.0f, 0,
                std::max(1.0f, 1.2f * s));
  }

  // Calm translucent frosted silver row for unselected / passive items.
  void DrawIdleRow(float vx, float vy, float vw, float vh, bool hovered,
                   bool active_passive = false) const {
    const float x0 = std::floor(Px(vx));
    const float y0 = std::floor(Py(vy));
    const float x1 = std::ceil(Px(vx + vw));
    const float y1 = std::ceil(Py(vy + vh));

    if (active_passive) {
      dl->AddRectFilledMultiColor(ImVec2(x0, y0), ImVec2(x1, y1), Col(104, 118, 152, 0.34f),
                                  Col(104, 118, 152, 0.34f), Col(74, 86, 116, 0.30f),
                                  Col(74, 86, 116, 0.30f));
      const float accent_w = std::max(2.5f, 3.0f * sx);
      dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + accent_w, y1), Col(128, 144, 255, 0.92f));
      dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), Col(200, 214, 240, 0.55f), 0.0f, 0,
                  std::max(1.0f, s));
    } else {
      const float alpha = hovered ? 0.26f : 0.14f;
      dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), Col(166, 176, 192, alpha));
      dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1),
                  hovered ? Col(230, 238, 250, 0.45f) : Col(215, 224, 238, 0.22f), 0.0f, 0, 1.0f);
    }
  }

  void DrawPlate(float vx, float vy, float vw, float vh, const char* label, float font_v) const {
    MetallicPlateStyle st;
    st.box_x = Px(vx);
    st.box_y = Py(vy);
    st.box_w = W(vw);
    st.box_h = H(vh);
    st.font_size = font_v * s;
    st.ui_scale_x = sx;
    st.ui_scale_y = sy;
    st.draw_arrows = false;
    st.plate_alpha = 1.0f;
    st.text_alpha = 1.0f;
    st.arrow_alpha = 0.0f;
    DrawMetallicPlate(dl, st, label);
  }

  ImFont* PickFont(bool use_bold) const { return use_bold ? bold : reg; }

  float MeasureText(float size_v, std::string_view text, bool use_bold = false) const {
    if (text.empty()) return 0.0f;
    ImFont* f = PickFont(use_bold);
    const float fs = FontPx(size_v);
    return f->CalcTextSizeA(fs, FLT_MAX, 0.0f, text.data(), text.data() + text.size()).x /
           std::max(0.01f, sx);
  }

  void DrawTextPlain(float vx, float vy, float size_v, ImU32 col, std::string_view text,
                     bool use_bold = false) const {
    if (text.empty()) return;
    ImFont* f = PickFont(use_bold);
    const float fs = FontPx(size_v);
    dl->AddText(f, fs, Pt(vx, vy), col, text.data(), text.data() + text.size());
  }

  void DrawTextShadow(float vx, float vy, float size_v, ImU32 col, std::string_view text,
                      bool use_bold = false) const {
    if (text.empty()) return;
    ImFont* f = PickFont(use_bold);
    const float fs = FontPx(size_v);
    const float off = std::max(1.0f, 1.1f * s);
    dl->AddText(f, fs, ImVec2(Px(vx) + off, Py(vy) + off), Col(0, 0, 0, 0.65f), text.data(),
                text.data() + text.size());
    dl->AddText(f, fs, Pt(vx, vy), col, text.data(), text.data() + text.size());
  }

  void DrawTextWrapped(float vx, float vy, float max_vw, float size_v, ImU32 col,
                       std::string_view text, bool use_bold = false) const {
    if (text.empty() || max_vw <= 8.0f) return;
    ImFont* f = PickFont(use_bold);
    const float fs = FontPx(size_v);
    const float wrap_px = W(max_vw);
    const float off = std::max(1.0f, s);
    dl->AddText(f, fs, ImVec2(Px(vx) + off, Py(vy) + off), Col(0, 0, 0, 0.55f), text.data(),
                text.data() + text.size(), wrap_px);
    dl->AddText(f, fs, Pt(vx, vy), col, text.data(), text.data() + text.size(), wrap_px);
  }

  std::string FitText(float size_v, std::string_view text, float max_vw,
                      bool use_bold = false) const {
    if (text.empty() || max_vw <= 4.0f) return {};
    if (MeasureText(size_v, text, use_bold) <= max_vw) return std::string(text);
    std::string out(text);
    while (out.size() > 3 && MeasureText(size_v, out + "...", use_bold) > max_vw) {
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
    if (right) {
      dl->AddTriangleFilled(ImVec2(cx + hs, cy), ImVec2(cx - hs * 0.6f, cy - hs * 0.85f),
                            ImVec2(cx - hs * 0.6f, cy + hs * 0.85f), f);
    } else {
      dl->AddTriangleFilled(ImVec2(cx - hs, cy), ImVec2(cx + hs * 0.6f, cy - hs * 0.85f),
                            ImVec2(cx + hs * 0.6f, cy + hs * 0.85f), f);
    }
  }

  void DrawEqBars(float vx, float vy, float vw, float vh, bool active, double t_sec,
                  bool on_light) const {
    constexpr int kBars = 4;
    const float gap = vw * 0.12f;
    const float bar_w = (vw - gap * (kBars - 1)) / kBars;
    for (int i = 0; i < kBars; ++i) {
      const float phase = static_cast<float>(t_sec * (7.2 + i * 2.1) + i * 1.4);
      const float frac = active ? (0.24f + 0.74f * (0.5f + 0.5f * std::sin(phase))) : 0.16f;
      const float bh = vh * frac;
      const float bx = vx + i * (bar_w + gap);
      const float by = vy + vh - bh;
      const ImU32 c = on_light ? (active ? Col(64, 80, 224, 0.96f) : Col(88, 96, 114, 0.45f))
                               : (active ? Col(152, 174, 255, 0.96f) : Col(140, 152, 174, 0.42f));
      dl->AddRectFilled(Pt(bx, by), Pt(bx + bar_w, vy + vh), c, std::max(1.0f, s * 0.7f));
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
  ImU32 col_a = IM_COL32(72, 186, 84, 255);
  ImU32 col_b = IM_COL32(224, 72, 66, 255);
  ImU32 col_x = IM_COL32(72, 134, 236, 255);
  ImU32 col_y = IM_COL32(236, 198, 56, 255);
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
      g.col_a = g.col_b = g.col_x = g.col_y = IM_COL32(238, 242, 250, 250);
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
      g.col_a = g.col_b = g.col_x = g.col_y = IM_COL32(238, 242, 250, 250);
      g.white_discs = true;
      break;
    case prompts::Style::kSteam:
      g.lb = "L1";
      g.rb = "R1";
      g.lt = "L2";
      g.rt = "R2";
      g.col_a = g.col_b = g.col_x = g.col_y = IM_COL32(238, 242, 250, 250);
      g.white_discs = true;
      break;
  }
  return g;
}

void DrawShoulderCap(const Canvas& c, float vx, float vy, float vw, float vh, const char* txt,
                     bool hovered) {
  c.dl->AddRectFilled(c.Pt(vx, vy), c.Pt(vx + vw, vy + vh),
                      hovered ? Col(244, 248, 255, 0.96f) : Col(216, 224, 238, 0.86f),
                      3.0f * c.s);
  c.dl->AddRect(c.Pt(vx, vy), c.Pt(vx + vw, vy + vh), Col(20, 24, 34, 0.90f), 3.0f * c.s, 0,
                std::max(1.0f, 1.1f * c.s));
  const float fs = 12.0f;
  const float fpx = c.FontPx(fs);
  const ImVec2 tsz = c.bold->CalcTextSizeA(fpx, FLT_MAX, 0.0f, txt);
  c.dl->AddText(c.bold, fpx,
                ImVec2(c.Px(vx + vw * 0.5f) - tsz.x * 0.5f, c.Py(vy + vh * 0.5f) - tsz.y * 0.5f),
                Col(20, 24, 34, 0.98f), txt);
}

float DrawFooterPrompt(const Canvas& c, float vx, float cy_v, const char* txt, bool round_btn,
                       ImU32 fill, bool dark_text, const char* action_label) {
  const float h_v = 22.0f;
  const float y_v = cy_v - h_v * 0.5f;
  const float fs = 12.0f;
  const float tw = c.MeasureText(fs, txt, true);
  const float w_v = round_btn ? std::max(22.0f, tw + 10.0f) : std::max(32.0f, tw + 14.0f);
  if (round_btn) {
    const ImVec2 center = c.Pt(vx + w_v * 0.5f, cy_v);
    const float r = (h_v * 0.5f) * c.s;
    c.dl->AddCircleFilled(center, r, fill, 24);
    c.dl->AddCircle(center, r, Col(18, 22, 30, 0.90f), 24, std::max(1.0f, 1.2f * c.s));
  } else {
    c.dl->AddRectFilled(c.Pt(vx, y_v), c.Pt(vx + w_v, y_v + h_v), Col(224, 232, 244, 0.92f),
                        3.5f * c.s);
    c.dl->AddRect(c.Pt(vx, y_v), c.Pt(vx + w_v, y_v + h_v), Col(24, 30, 40, 0.92f), 3.5f * c.s, 0,
                  std::max(1.0f, 1.1f * c.s));
  }
  const ImU32 fg = (round_btn && !dark_text) ? Col(254, 255, 255, 0.98f) : Col(18, 22, 30, 0.98f);
  const float fpx = c.FontPx(fs);
  const ImVec2 tsz = c.bold->CalcTextSizeA(fpx, FLT_MAX, 0.0f, txt);
  c.dl->AddText(c.bold, fpx,
                ImVec2(c.Px(vx + w_v * 0.5f) - tsz.x * 0.5f, c.Py(cy_v) - tsz.y * 0.5f), fg, txt);

  const float lx = vx + w_v + 7.0f;
  const float label_fs = 14.0f;
  const float lfpx = c.FontPx(label_fs);
  const ImVec2 lsz = c.reg->CalcTextSizeA(lfpx, FLT_MAX, 0.0f, action_label);
  c.dl->AddText(c.reg, lfpx, ImVec2(c.Px(lx), c.Py(cy_v) - lsz.y * 0.5f), Col(232, 238, 248, 0.94f),
                action_label);
  return w_v + 7.0f + lsz.x / std::max(0.01f, c.sx) + 22.0f;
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

std::string TrackSubtitleLine(const TrackInfo& t) {
  if (!IsBattleCategory(t.category)) {
    if (!t.subtitle.empty() && t.subtitle != t.category) {
      return t.subtitle + "  -  " + t.category;
    }
    return t.category;
  }
  return t.subtitle;
}

const SlotConfig& SlotForScreen(const jukebox::Config& cfg, ScreenRow r) {
  switch (r) {
    case ScreenRow::kMainMenu: return cfg.menu_slot;
    case ScreenRow::kCharSelect: return cfg.char_select_slot;
    case ScreenRow::kOnlineMenu: return cfg.online_slot;
    case ScreenRow::kSparring: return cfg.sparring_slot;
    case ScreenRow::kCount: break;
  }
  return cfg.menu_slot;
}

// Draws tracked uppercase text in native atlas-texel coordinates and transforms vertices so ink
// height equals `target_h_px`, aspect stretches by `stretch_x`, right edge lands at
// `right_px + off_x`, and vertical center lands at `center_y_px + off_y`.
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

  float min_y = dl->VtxBuffer[vtx_begin].pos.y;
  float max_y = min_y;
  float max_x = dl->VtxBuffer[vtx_begin].pos.x;
  for (int i = vtx_begin + 1; i < vtx_end; ++i) {
    const ImVec2& p = dl->VtxBuffer[i].pos;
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

ImFont* TryLoadFont(ImFontAtlas* atlas, std::span<const char* const> candidates, float size_px,
                    int oversample_h, int oversample_v, const ImWchar* ranges, const char* tag) {
  std::error_code ec;
  for (const char* path : candidates) {
    if (!std::filesystem::exists(path, ec)) continue;
    ImFontConfig cfg;
    cfg.OversampleH = oversample_h;
    cfg.OversampleV = oversample_v;
    cfg.PixelSnapH = false;
    if (ImFont* f = atlas->AddFontFromFileTTF(path, size_px, &cfg, ranges)) {
      REXLOG_INFO("[doa4][JUKEBOX] {} font: {} ({}px, {}x{})", tag, path, size_px, oversample_h,
                  oversample_v);
      return f;
    }
  }
  REXLOG_INFO("[doa4][JUKEBOX] {} font: default fallback", tag);
  return nullptr;
}

}  // namespace

void AddSettingsLabelFont(ImFontAtlas* atlas) {
  if (!atlas) return;
  static constexpr ImWchar kAsciiRanges[] = {0x0020, 0x007E, 0};

  // 1. Settings row 6 ("JUKEBOX") font: rasterized at native 720p texel density (18 px, 1x1
  // oversampling) so GPU bilinear filtering matches DOA4's 720p spOption.xpr WARNING / EXIT
  // sprites identically at 720p, 1080p, 1440p, and 4K.
  static constexpr std::array<const char*, 4> kSettingsCandidates = {{
#if defined(_WIN32)
      "C:\\Windows\\Fonts\\YuGothB.ttc",
      "C:\\Windows\\Fonts\\tahomabd.ttf",
      "C:\\Windows\\Fonts\\arialbd.ttf",
      "C:\\Windows\\Fonts\\seguisb.ttf",
#else
      "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
      "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
      "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
      "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
#endif
  }};
  g_settings_label_font =
      TryLoadFont(atlas, kSettingsCandidates, 18.0f, 1, 1, kAsciiRanges, "settings label");

  // 2. Crisp Jukebox UI regular & bold fonts for clean AAA console typography.
  static constexpr std::array<const char*, 3> kUiRegCandidates = {{
#if defined(_WIN32)
      "C:\\Windows\\Fonts\\seguisb.ttf",
      "C:\\Windows\\Fonts\\segoeui.ttf",
      "C:\\Windows\\Fonts\\arial.ttf",
#else
      "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
      "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
      "/usr/share/fonts/TTF/DejaVuSans.ttf",
#endif
  }};
  static constexpr std::array<const char*, 3> kUiBoldCandidates = {{
#if defined(_WIN32)
      "C:\\Windows\\Fonts\\segoeuib.ttf",
      "C:\\Windows\\Fonts\\arialbd.ttf",
      "C:\\Windows\\Fonts\\seguisb.ttf",
#else
      "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
      "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
      "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
#endif
  }};
  g_ui_regular_font = TryLoadFont(atlas, kUiRegCandidates, 28.0f, 2, 2, kAsciiRanges, "ui regular");
  g_ui_bold_font = TryLoadFont(atlas, kUiBoldCandidates, 32.0f, 2, 2, kAsciiRanges, "ui bold");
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

  // Measured 1:1 against retail 720p spOption.xpr WARNING / EXIT sprites:
  //   base_font_px = 18.0f (fixed 1x 720p atlas size -> authentic GPU bilinear upscaling at 1440p/4K)
  //   tracking_px = 2.2f in 18px atlas space (~109px total width at 720p, matching WARNING's 109px)
  //   cap height = 13.8 * sy, stretch_x = 1.12, right edge x = 419.0, center y = 387.5.
  const float right_px = vp.x + 419.0f * sx;
  const float center_y_px = vp.y + 387.5f * sy;
  const float target_h_px = 13.8f * sy;
  constexpr float base_font_px = 18.0f;
  const float tracking_px = 2.2f;
  constexpr float kStretchX = 1.12f;
  constexpr const char* kLabel = "JUKEBOX";

  ImDrawList* dl = ImGui::GetBackgroundDrawList();
  dl->PushClipRect(ImVec2(vp.x, vp.y), ImVec2(vp.x + vp.width, vp.y + vp.height), true);

  if (st.selected) {
    // Smooth radial cobalt-blue halo matching retail selected WARNING / EXIT sprites (RGB 104,115,252).
    const float glow_a = alpha * std::clamp(st.pulse, 0.55f, 1.0f);
    struct Ring {
      float radius_v;
      int steps;
      float alpha_mul;
    };
    constexpr std::array<Ring, 3> kRings = {{
        {2.8f, 12, 0.16f},
        {1.7f, 12, 0.36f},
        {0.9f, 8, 0.68f},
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
    // Authentic 720p-native dark upper-left bevel matching retail unselected WARNING / EXIT.
    DrawMatchedSettingsLabelPass(dl, font, base_font_px, tracking_px, target_h_px, kStretchX,
                                 right_px, center_y_px, 0.0f, -1.6f * sy,
                                 Col(42, 42, 42, 0.72f * alpha), kLabel);
    DrawMatchedSettingsLabelPass(dl, font, base_font_px, tracking_px, target_h_px, kStretchX,
                                 right_px, center_y_px, -0.7f * sx, -0.9f * sy,
                                 Col(54, 54, 54, 0.50f * alpha), kLabel);
    DrawMatchedSettingsLabelPass(dl, font, base_font_px, tracking_px, target_h_px, kStretchX,
                                 right_px, center_y_px, 0.6f * sx, -0.9f * sy,
                                 Col(64, 64, 64, 0.30f * alpha), kLabel);
  }

  // Bright pure-white core pass (with subtle core reinforcement matching retail 250+ stroke luminance).
  DrawMatchedSettingsLabelPass(dl, font, base_font_px, tracking_px, target_h_px, kStretchX,
                               right_px, center_y_px, 0.0f, 0.0f,
                               Col(255, 255, 255, 0.98f * alpha), kLabel);
  DrawMatchedSettingsLabelPass(dl, font, base_font_px, tracking_px, target_h_px, kStretchX,
                               right_px, center_y_px, 0.0f, 0.0f,
                               Col(255, 255, 255, 0.30f * alpha), kLabel);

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
  if (res.batch_applied) {
    const std::string gname = jukebox::GameDisplayName(state_.active_game());
    switch (*res.batch_applied) {
      case Batch::kAll: status_flash_ = "Enabled all " + gname + " tracks."; break;
      case Batch::kBattleDefaults: status_flash_ = "Applied " + gname + " Battle Defaults."; break;
      case Batch::kNone: status_flash_ = "Cleared all " + gname + " tracks."; break;
    }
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
    // row 6 never leaks an immediate confirm press into the first page.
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
    ApplyStepResult(state_.HandleAction(step < 0 ? Action::kPagePrev : Action::kPageNext));
  }
  const uint16_t pressed = uint16_t(s.buttons & ~prev_btn);
  if ((pressed & kPadX) != 0) ApplyStepResult(state_.HandleAction(Action::kPreview));
  if ((pressed & kPadY) != 0) ApplyStepResult(state_.HandleAction(Action::kToggleGame));
  const bool lt_edge = (lt > kTriggerThresh && prev_lt <= kTriggerThresh);
  const bool rt_edge = (rt > kTriggerThresh && prev_rt <= kTriggerThresh);
  if (lt_edge || rt_edge) ApplyStepResult(state_.HandleAction(Action::kFocusToolbar));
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
    ApplyStepResult(state_.HandleAction(Action::kPagePrev));
  }
  if (ImGui::IsKeyPressed(ImGuiKey_RightBracket, false) || ImGui::IsKeyPressed(ImGuiKey_E, false)) {
    ApplyStepResult(state_.HandleAction(Action::kPageNext));
  }
  if (ImGui::IsKeyPressed(ImGuiKey_Tab, false)) {
    ApplyStepResult(state_.HandleAction(Action::kFocusToolbar));
  }
  if (ImGui::IsKeyPressed(ImGuiKey_Backspace, false)) {
    ApplyStepResult(state_.HandleAction(Action::kCancel));
  }
}

void JukeboxDialog::EnsureScrollVisible(int idx, float list_h, float row_h) {
  const size_t gi = static_cast<size_t>(state_.active_game());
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

  // Pause Jukebox input while ReXGlue's Esc overlay is on top, keeping Jukebox rendered beneath it.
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
  c.reg = g_ui_regular_font ? g_ui_regular_font : ImGui::GetFont();
  c.bold = g_ui_bold_font ? g_ui_bold_font : c.reg;

  const ImVec2 mp = input_enabled ? io.MousePos : ImVec2(-1e9f, -1e9f);
  const bool left_click = input_enabled && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
  const bool right_click = input_enabled && ImGui::IsMouseClicked(ImGuiMouseButton_Right);
  const float mouse_wheel = input_enabled ? io.MouseWheel : 0.0f;

  // Authentic DOA4 60-frame breathing pulse.
  const float pulse = 0.80f + 0.20f * static_cast<float>(
                                          std::sin((double(frame_counter_ % 60u) / 60.0) * kTwoPi));
  const float arrow_blink =
      0.42f + 0.58f * (0.5f + 0.5f * static_cast<float>(std::sin(now_sec * 5.8)));

  // Calm translucent atmospheric veil letting DOA4's live 3D Sakura backdrop breathe behind glass.
  dl->AddRectFilledMultiColor(ImVec2(0.0f, 0.0f), io.DisplaySize, Col(12, 16, 24, 0.42f),
                              Col(12, 16, 24, 0.42f), Col(10, 14, 22, 0.54f),
                              Col(10, 14, 22, 0.54f));

  const PromptGlyphs glyphs = GlyphsForStyle(prompts::Running());
  const auto& cfg = state_.config();
  const bool in_picker = (state_.picker_target() != PickerTarget::kNone);

  // ==============================================================================================
  // 1. TOP CHROME HEADER BAR (Title + 3-Tab Navigation + Minimal Now Playing)
  // ==============================================================================================
  c.DrawGlassPanel(kFrameX, kHeaderY, kFrameW, kHeaderH, 0.84f);
  c.DrawPlate(kFrameX + 16.0f, kHeaderY + 12.0f, 168.0f, 42.0f, "JUKEBOX", 22.0f);

  if (!in_picker) {
    // 3 Top-Level Page Tabs flanked by LB / RB shoulder caps.
    const float nav_x = kFrameX + 206.0f;
    const float tab_y = kHeaderY + 14.0f;
    const float tab_h = 38.0f;
    const float cap_w = 34.0f;
    const float cap_h = 22.0f;
    const float cap_y = tab_y + (tab_h - cap_h) * 0.5f;

    const bool lb_hov = c.Hovered(nav_x, tab_y, cap_w, tab_h, mp);
    DrawShoulderCap(c, nav_x, cap_y, cap_w, cap_h, glyphs.lb, lb_hov);
    if (left_click && lb_hov) ApplyStepResult(state_.HandleAction(Action::kPagePrev));

    const float tabs_start_x = nav_x + cap_w + 10.0f;
    constexpr float kTabW = 122.0f;
    constexpr float kTabGap = 8.0f;
    for (int i = 0; i < static_cast<int>(Page::kCount); ++i) {
      const Page pg = static_cast<Page>(i);
      const float tx = tabs_start_x + i * (kTabW + kTabGap);
      const bool active = (state_.page() == pg);
      const bool hov = c.Hovered(tx, tab_y, kTabW, tab_h, mp);
      if (active) {
        c.DrawFocusBar(tx, tab_y, kTabW, tab_h, pulse, false);
        const char* lbl = PageLabel(pg);
        const float lw = c.MeasureText(15.0f, lbl, true);
        c.DrawTextPlain(tx + (kTabW - lw) * 0.5f, tab_y + 10.5f, 15.0f, Col(18, 22, 32, 0.98f), lbl,
                        true);
      } else {
        c.DrawIdleRow(tx, tab_y, kTabW, tab_h, hov, false);
        const char* lbl = PageLabel(pg);
        const float lw = c.MeasureText(14.5f, lbl, true);
        c.DrawTextShadow(tx + (kTabW - lw) * 0.5f, tab_y + 11.0f, 14.5f,
                         hov ? Col(246, 250, 255, 0.96f) : Col(206, 214, 228, 0.86f), lbl, true);
      }
      if (left_click && hov) state_.SelectPage(pg);
    }

    const float rb_x = tabs_start_x + 3.0f * kTabW + 2.0f * kTabGap + 10.0f;
    const bool rb_hov = c.Hovered(rb_x, tab_y, cap_w, tab_h, mp);
    DrawShoulderCap(c, rb_x, cap_y, cap_w, cap_h, glyphs.rb, rb_hov);
    if (left_click && rb_hov) ApplyStepResult(state_.HandleAction(Action::kPageNext));
  } else {
    // Modal Track Picker header breadcrumb.
    const float px0 = kFrameX + 210.0f;
    c.DrawTextShadow(px0, kHeaderY + 13.0f, 12.0f, Col(154, 174, 255, 0.96f), "ASSIGN SCREEN BGM",
                     true);
    const std::string target_title = PickerTargetLabel(state_.picker_target());
    c.DrawTextShadow(px0, kHeaderY + 30.0f, 20.0f, Col(248, 250, 255, 0.98f), target_title, true);
  }

  // Subtle vertical chrome separator before Now Playing module.
  const float div_x = kFrameX + 694.0f;
  dl->AddLine(c.Pt(div_x, kHeaderY + 12.0f), c.Pt(div_x, kHeaderY + kHeaderH - 12.0f),
              Col(220, 230, 246, 0.28f), std::max(1.0f, c.s));

  // Minimalist Now Playing readout (right side of header).
  const float np_x = div_x + 18.0f;
  const float np_right = kFrameX + kFrameW - 52.0f;
  const float np_max_w = np_right - np_x;

  if (now_playing_is_preview_) {
    dl->AddCircleFilled(c.Pt(np_x + 4.5f, kHeaderY + 17.5f), 4.0f * c.s,
                        Col(128, 146, 255, 0.98f), 14);
    c.DrawTextShadow(np_x + 14.0f, kHeaderY + 10.0f, 11.5f, Col(178, 194, 255, 0.96f), "PREVIEWING",
                     true);
  } else {
    c.DrawTextShadow(np_x, kHeaderY + 10.0f, 11.5f, Col(176, 186, 204, 0.88f), "NOW PLAYING", true);
  }

  if (have_now_playing_) {
    const std::string time_str = FormatNowPlayingTiming(now_playing_pos_sec_, now_playing_dur_sec_);
    const float tw = c.MeasureText(12.5f, time_str, false);
    c.DrawTextShadow(np_right - tw, kHeaderY + 9.5f, 12.5f, Col(224, 234, 250, 0.94f), time_str);
  }

  const std::string np_line =
      have_now_playing_ ? (std::string(jukebox::GameDisplayName(now_playing_game_)) + "  -  " +
                           now_playing_title_)
                        : "Retail DOA4 BGM";
  c.DrawTextShadow(np_x, kHeaderY + 27.0f, 16.0f, Col(246, 249, 255, 0.98f),
                   c.FitText(16.0f, np_line, np_max_w, false));

  if (have_now_playing_) {
    const float bar_y = kHeaderY + 51.0f;
    const float bar_h = 3.5f;
    dl->AddRectFilled(c.Pt(np_x, bar_y), c.Pt(np_right, bar_y + bar_h), Col(255, 255, 255, 0.14f),
                      1.5f * c.s);
    if (now_playing_dur_sec_ > 0.5) {
      const float frac =
          static_cast<float>(std::clamp(now_playing_pos_sec_ / now_playing_dur_sec_, 0.0, 1.0));
      const float fill_w = np_max_w * frac;
      if (fill_w > 1.0f) {
        dl->AddRectFilledMultiColor(c.Pt(np_x, bar_y), c.Pt(np_x + fill_w, bar_y + bar_h),
                                    Col(104, 118, 252, 0.96f), Col(220, 232, 255, 0.98f),
                                    Col(220, 232, 255, 0.98f), Col(104, 118, 252, 0.96f));
      }
    }
  }
  c.DrawEqBars(kFrameX + kFrameW - 38.0f, kHeaderY + 21.0f, 22.0f, 24.0f, have_now_playing_,
               now_sec, false);

  // ==============================================================================================
  // 2. MAIN WORKSPACE (Page 1: MODES | Page 2: SCREENS | Page 3 / Picker: PLAYLIST)
  // ==============================================================================================
  if (!in_picker && state_.page() == Page::kModes) {
    constexpr float kMainW = 704.0f;
    constexpr float kInfoX = kFrameX + kMainW + 16.0f;
    constexpr float kInfoW = kFrameW - kMainW - 16.0f;

    c.DrawGlassPanel(kFrameX, kBodyY, kMainW, kBodyH, 0.80f);
    c.DrawTextShadow(kFrameX + 24.0f, kBodyY + 18.0f, 13.0f, Col(198, 208, 226, 0.92f),
                     "PLAYBACK & BATTLE RULES", true);
    dl->AddLine(c.Pt(kFrameX + 22.0f, kBodyY + 42.0f),
                c.Pt(kFrameX + kMainW - 22.0f, kBodyY + 42.0f), Col(220, 230, 246, 0.24f), 1.0f);

    const auto mode_value = [&](ModeRow r) -> std::string {
      switch (r) {
        case ModeRow::kPreset: return PresetLabel(cfg.preset);
        case ModeRow::kPlayOrder: return PlayOrderLabel(cfg.play_order);
        case ModeRow::kFightBgm: return VersusModeLabel(cfg.versus_mode);
        case ModeRow::kStoryBgm: return StoryModeLabel(cfg.story_time_attack_mode);
        case ModeRow::kKeepCrashClub: return cfg.keep_crash_club ? "ON" : "OFF";
        case ModeRow::kKeepHaloStage: return cfg.keep_halo_stage ? "ON" : "OFF";
        case ModeRow::kReset:
          return state_.reset_armed() ? "Press Confirm Again to Reset" : "";
        case ModeRow::kCount: break;
      }
      return {};
    };

    float ry = kBodyY + 56.0f;
    constexpr float kRowH = 50.0f;
    constexpr float kRowGap = 10.0f;
    const float rx = kFrameX + 20.0f;
    const float rw = kMainW - 40.0f;

    for (const ModeRowSpec& spec : kModeRows) {
      if (spec.divider_before) {
        ry += 6.0f;
        dl->AddLine(c.Pt(rx + 6.0f, ry - 4.0f), c.Pt(rx + rw - 6.0f, ry - 4.0f),
                    Col(220, 230, 246, 0.18f), 1.0f);
        ry += 8.0f;
      }
      const int ri = static_cast<int>(spec.row);
      const bool focused = (state_.mode_row() == ri);
      const bool hov = c.Hovered(rx, ry, rw, kRowH, mp);
      const bool is_reset = (spec.row == ModeRow::kReset);
      const bool is_reset_armed = (is_reset && state_.reset_armed());

      if (focused) {
        c.DrawFocusBar(rx, ry, rw, kRowH, pulse, is_reset_armed);
      } else {
        c.DrawIdleRow(rx, ry, rw, kRowH, hov, false);
      }

      if (is_reset) {
        const std::string txt =
            is_reset_armed ? "Press Confirm Again to Reset" : spec.label;
        const float tw = c.MeasureText(15.5f, txt, true);
        const float tx = rx + (rw - tw) * 0.5f;
        if (focused) {
          c.DrawTextPlain(tx, ry + 15.5f, 15.5f, Col(24, 24, 30, 0.98f), txt, true);
        } else {
          c.DrawTextShadow(tx, ry + 15.5f, 15.5f,
                           is_reset_armed ? Col(255, 214, 132, 0.98f) : Col(224, 206, 206, 0.92f),
                           txt, true);
        }
      } else {
        const ImU32 lbl_col = focused ? Col(18, 22, 32, 0.98f) : Col(240, 244, 252, 0.95f);
        const ImU32 val_col = focused ? Col(32, 46, 92, 0.98f) : Col(208, 220, 244, 0.96f);
        const float val_zone_w = 258.0f;
        const float val_zone_x = rx + rw - val_zone_w - 14.0f;

        if (focused) {
          c.DrawTextPlain(rx + 22.0f, ry + 15.5f, 16.0f, lbl_col, spec.label, true);
        } else {
          c.DrawTextShadow(rx + 22.0f, ry + 15.5f, 16.0f, lbl_col, spec.label, false);
        }

        const std::string val = mode_value(spec.row);
        const std::string val_disp = c.FitText(15.5f, val, val_zone_w - 42.0f, focused);
        const float vw_txt = c.MeasureText(15.5f, val_disp, focused);
        const float vx_txt = val_zone_x + (val_zone_w - vw_txt) * 0.5f;
        if (focused) {
          c.DrawTextPlain(vx_txt, ry + 15.5f, 15.5f, val_col, val_disp, true);
        } else {
          c.DrawTextShadow(vx_txt, ry + 15.5f, 15.5f, val_col, val_disp, false);
        }

        const ImU32 chev_col = focused ? Col(58, 72, 210, 0.95f) : Col(200, 212, 234, 0.65f);
        const float chev_a = focused ? arrow_blink : (hov ? 0.92f : 0.42f);
        c.DrawChevron(val_zone_x + 12.0f, ry + kRowH * 0.5f, 5.5f, false, chev_col, chev_a);
        c.DrawChevron(val_zone_x + val_zone_w - 12.0f, ry + kRowH * 0.5f, 5.5f, true, chev_col,
                      chev_a);
      }

      if (left_click && hov) {
        int dir = 0;
        if (!is_reset) {
          const float val_zone_w = 258.0f;
          const float val_zone_x = rx + rw - val_zone_w - 14.0f;
          if (mp.x >= c.Px(val_zone_x) && mp.x <= c.Px(val_zone_x + 34.0f)) dir = -1;
          else if (mp.x >= c.Px(val_zone_x + val_zone_w - 34.0f) &&
                   mp.x <= c.Px(val_zone_x + val_zone_w)) {
            dir = 1;
          }
        }
        ApplyStepResult(state_.ClickModeRow(ri, dir));
        if (close_posted_) {
          ImGui::End();
          return;
        }
      }
      ry += kRowH + kRowGap;
    }

    // Right Column: Calm Context Help + Active Pool Overview.
    c.DrawGlassPanel(kInfoX, kBodyY, kInfoW, kBodyH, 0.78f);
    const ModeRowSpec& cur_spec = kModeRows[static_cast<size_t>(state_.mode_row())];
    c.DrawTextShadow(kInfoX + 24.0f, kBodyY + 20.0f, 13.0f, Col(166, 182, 255, 0.96f),
                     cur_spec.help_title, true);
    dl->AddRectFilled(c.Pt(kInfoX + 24.0f, kBodyY + 42.0f), c.Pt(kInfoX + 76.0f, kBodyY + 45.0f),
                      Col(104, 118, 252, 0.95f));
    c.DrawTextWrapped(kInfoX + 24.0f, kBodyY + 58.0f, kInfoW - 48.0f, 15.0f,
                      Col(228, 234, 246, 0.92f), cur_spec.help_body);

    const float pool_y = kBodyY + 230.0f;
    dl->AddLine(c.Pt(kInfoX + 22.0f, pool_y), c.Pt(kInfoX + kInfoW - 22.0f, pool_y),
                Col(220, 230, 246, 0.22f), 1.0f);
    c.DrawTextShadow(kInfoX + 24.0f, pool_y + 18.0f, 13.0f, Col(198, 208, 226, 0.92f),
                     "ACTIVE PLAYLIST POOL", true);

    float gy = pool_y + 50.0f;
    for (int i = 0; i < static_cast<int>(Game::kCount); ++i) {
      const Game g = static_cast<Game>(i);
      const bool on = cfg.enabled_games[static_cast<size_t>(i)];
      const size_t imp = state_.ImportedCount(g);
      const size_t act = state_.ActiveCount(g);

      const ImU32 dot_col = (imp == 0) ? Col(118, 126, 142, 0.55f)
                            : on       ? Col(116, 134, 255, 0.98f)
                                       : Col(140, 148, 166, 0.65f);
      dl->AddCircleFilled(c.Pt(kInfoX + 30.0f, gy + 11.0f), 4.5f * c.s, dot_col, 16);
      c.DrawTextShadow(kInfoX + 44.0f, gy + 2.0f, 15.5f,
                       (imp > 0 && on) ? Col(244, 248, 255, 0.96f) : Col(166, 174, 190, 0.78f),
                       jukebox::GameDisplayName(g), true);

      const std::string stat =
          (imp == 0) ? "Not imported"
          : on       ? (std::to_string(act) + " / " + std::to_string(imp) + " tracks")
                     : "Excluded";
      const float sw = c.MeasureText(14.0f, stat);
      c.DrawTextShadow(kInfoX + kInfoW - 24.0f - sw, gy + 3.5f, 14.0f,
                       (imp > 0 && on) ? Col(210, 224, 248, 0.92f) : Col(146, 154, 170, 0.72f),
                       stat);

      // Clean thin ratio bar.
      const float bx0 = kInfoX + 44.0f;
      const float bx1 = kInfoX + kInfoW - 24.0f;
      const float by0 = gy + 26.0f;
      dl->AddRectFilled(c.Pt(bx0, by0), c.Pt(bx1, by0 + 3.0f), Col(255, 255, 255, 0.12f));
      if (imp > 0 && on && act > 0) {
        const float frac = static_cast<float>(act) / static_cast<float>(imp);
        dl->AddRectFilled(c.Pt(bx0, by0), c.Pt(bx0 + (bx1 - bx0) * frac, by0 + 3.0f),
                          Col(114, 130, 255, 0.90f));
      }
      gy += 48.0f;
    }

    c.DrawTextShadow(kInfoX + 24.0f, kBodyY + kBodyH - 36.0f, 13.0f, Col(174, 188, 212, 0.84f),
                     "Switch to SCREENS or PLAYLIST with shoulder buttons.");

  } else if (!in_picker && state_.page() == Page::kScreens) {
    // ============================================================================================
    // Page 2: SCREENS (Main Menu, Character Select, DOA Online, Sparring)
    // ============================================================================================
    constexpr float kMainW = 704.0f;
    constexpr float kInfoX = kFrameX + kMainW + 16.0f;
    constexpr float kInfoW = kFrameW - kMainW - 16.0f;

    c.DrawGlassPanel(kFrameX, kBodyY, kMainW, kBodyH, 0.80f);
    c.DrawTextShadow(kFrameX + 24.0f, kBodyY + 18.0f, 13.0f, Col(198, 208, 226, 0.92f),
                     "MENUS, CHARACTER SELECT & TRAINING", true);
    dl->AddLine(c.Pt(kFrameX + 22.0f, kBodyY + 42.0f),
                c.Pt(kFrameX + kMainW - 22.0f, kBodyY + 42.0f), Col(220, 230, 246, 0.24f), 1.0f);

    float ry = kBodyY + 60.0f;
    constexpr float kCardH = 98.0f;
    constexpr float kCardGap = 16.0f;
    const float rx = kFrameX + 20.0f;
    const float rw = kMainW - 40.0f;

    for (const ScreenRowSpec& spec : kScreenRows) {
      const int ri = static_cast<int>(spec.row);
      const bool focused = (state_.screen_row() == ri);
      const bool hov = c.Hovered(rx, ry, rw, kCardH, mp);
      const SlotConfig& slot = SlotForScreen(cfg, spec.row);

      if (focused) {
        c.DrawFocusBar(rx, ry, rw, kCardH, pulse, false);
      } else {
        c.DrawIdleRow(rx, ry, rw, kCardH, hov, false);
      }

      const ImU32 title_col = focused ? Col(18, 22, 32, 0.98f) : Col(244, 248, 255, 0.96f);
      const ImU32 sub_col = focused ? Col(62, 72, 92, 0.92f) : Col(176, 188, 208, 0.86f);
      const ImU32 val_col = focused ? Col(44, 58, 176, 0.98f) : Col(206, 220, 248, 0.96f);

      const float val_zone_w = 246.0f;
      const float val_zone_x = rx + rw - val_zone_w - 14.0f;

      if (focused) {
        c.DrawTextPlain(rx + 22.0f, ry + 16.0f, 18.0f, title_col, spec.title, true);
      } else {
        c.DrawTextShadow(rx + 22.0f, ry + 16.0f, 18.0f, title_col, spec.title, true);
      }

      // Clean mode selector on the right.
      const char* mode_lbl =
          spec.inherits_main ? InheritSlotModeLabel(slot.mode) : SlotModeLabel(slot.mode);
      const float mw = c.MeasureText(15.0f, mode_lbl, true);
      const float mx = val_zone_x + (val_zone_w - mw) * 0.5f;
      if (focused) {
        c.DrawTextPlain(mx, ry + 18.0f, 15.0f, val_col, mode_lbl, true);
      } else {
        c.DrawTextShadow(mx, ry + 18.0f, 15.0f, val_col, mode_lbl, false);
      }

      const ImU32 chev_col = focused ? Col(64, 78, 224, 0.95f) : Col(198, 212, 236, 0.62f);
      const float chev_a = focused ? arrow_blink : (hov ? 0.90f : 0.40f);
      c.DrawChevron(val_zone_x + 10.0f, ry + 27.0f, 5.5f, false, chev_col, chev_a);
      c.DrawChevron(val_zone_x + val_zone_w - 10.0f, ry + 27.0f, 5.5f, true, chev_col, chev_a);

      // Second line: exact assigned track or calm scope subtitle.
      std::string line2;
      if (slot.mode == SlotMode::kPinned) {
        if (const TrackInfo* t = state_.FindTrack(slot.track_id)) {
          line2 = std::string(jukebox::GameDisplayName(t->game)) + "  -  " + t->title;
        } else {
          line2 = "No track chosen yet  (press Confirm to choose)";
        }
      } else if (slot.mode == SlotMode::kPlaylist) {
        line2 = "Draws from your active Jukebox playlist";
      } else {
        line2 = spec.subtitle;
      }
      const float line2_max_w = rw - 44.0f;
      c.DrawTextPlain(rx + 22.0f, ry + 48.0f, 14.0f, sub_col,
                      c.FitText(14.0f, line2, line2_max_w));

      // Subtle action hint on the focused card.
      if (focused) {
        const char* hint = "Confirm: Choose Track from Library";
        const float hw = c.MeasureText(12.0f, hint, true);
        c.DrawTextPlain(rx + rw - hw - 22.0f, ry + 72.0f, 12.0f, Col(70, 82, 168, 0.92f), hint,
                        true);
      }

      if (left_click && hov) {
        int dir = 0;
        if (mp.x >= c.Px(val_zone_x) && mp.x <= c.Px(val_zone_x + 34.0f)) dir = -1;
        else if (mp.x >= c.Px(val_zone_x + val_zone_w - 34.0f) &&
                 mp.x <= c.Px(val_zone_x + val_zone_w)) {
          dir = 1;
        }
        ApplyStepResult(state_.ClickScreenRow(ri, dir));
        if (close_posted_) {
          ImGui::End();
          return;
        }
      }
      ry += kCardH + kCardGap;
    }

    // Right Column: Focused Screen Detail & Assigned Track Card.
    c.DrawGlassPanel(kInfoX, kBodyY, kInfoW, kBodyH, 0.78f);
    const ScreenRowSpec& cur_spec = kScreenRows[static_cast<size_t>(state_.screen_row())];
    const SlotConfig& cur_slot = SlotForScreen(cfg, cur_spec.row);

    c.DrawTextShadow(kInfoX + 24.0f, kBodyY + 20.0f, 13.0f, Col(166, 182, 255, 0.96f),
                     cur_spec.title, true);
    dl->AddRectFilled(c.Pt(kInfoX + 24.0f, kBodyY + 42.0f), c.Pt(kInfoX + 76.0f, kBodyY + 45.0f),
                      Col(104, 118, 252, 0.95f));
    c.DrawTextWrapped(kInfoX + 24.0f, kBodyY + 58.0f, kInfoW - 48.0f, 15.0f,
                      Col(228, 234, 246, 0.92f), cur_spec.detail_body);

    const float card_y = kBodyY + 224.0f;
    dl->AddLine(c.Pt(kInfoX + 22.0f, card_y), c.Pt(kInfoX + kInfoW - 22.0f, card_y),
                Col(220, 230, 246, 0.22f), 1.0f);
    c.DrawTextShadow(kInfoX + 24.0f, card_y + 18.0f, 13.0f, Col(198, 208, 226, 0.92f),
                     "CURRENT ASSIGNMENT", true);

    const float box_y = card_y + 48.0f;
    c.DrawIdleRow(kInfoX + 22.0f, box_y, kInfoW - 44.0f, 128.0f, false,
                  cur_slot.mode != SlotMode::kDefault);

    const char* cur_mode =
        cur_spec.inherits_main ? InheritSlotModeLabel(cur_slot.mode) : SlotModeLabel(cur_slot.mode);
    c.DrawTextShadow(kInfoX + 38.0f, box_y + 16.0f, 13.0f, Col(176, 192, 255, 0.96f), cur_mode,
                     true);

    if (cur_slot.mode == SlotMode::kPinned) {
      if (const TrackInfo* t = state_.FindTrack(cur_slot.track_id)) {
        c.DrawTextShadow(kInfoX + 38.0f, box_y + 42.0f, 17.5f, Col(248, 250, 255, 0.98f),
                         c.FitText(17.5f, t->title, kInfoW - 76.0f, true), true);
        std::string meta = jukebox::GameDisplayName(t->game);
        if (!t->subtitle.empty()) meta += "  -  " + t->subtitle;
        c.DrawTextShadow(kInfoX + 38.0f, box_y + 68.0f, 13.5f, Col(192, 204, 224, 0.88f),
                         c.FitText(13.5f, meta, kInfoW - 76.0f));
        if (t->sample_rate > 0u && t->total_frames > 0u) {
          const double d =
              static_cast<double>(t->total_frames) / static_cast<double>(t->sample_rate);
          const std::string dur = "Length  " + FormatMmSs(static_cast<int>(std::lround(d)));
          c.DrawTextShadow(kInfoX + 38.0f, box_y + 94.0f, 13.0f, Col(170, 184, 208, 0.84f), dur);
        }
      } else {
        c.DrawTextShadow(kInfoX + 38.0f, box_y + 48.0f, 15.5f, Col(232, 236, 246, 0.90f),
                         "No track assigned yet.");
        c.DrawTextShadow(kInfoX + 38.0f, box_y + 74.0f, 13.5f, Col(176, 188, 208, 0.82f),
                         "Press Confirm to pick any track.");
      }
    } else if (cur_slot.mode == SlotMode::kPlaylist) {
      c.DrawTextShadow(kInfoX + 38.0f, box_y + 48.0f, 15.5f, Col(240, 244, 252, 0.94f),
                       "Active Jukebox Playlist");
      c.DrawTextShadow(kInfoX + 38.0f, box_y + 74.0f, 13.5f, Col(182, 194, 214, 0.86f),
                       "Follows your Play Order & enabled tracks.");
    } else {
      c.DrawTextShadow(kInfoX + 38.0f, box_y + 48.0f, 15.5f, Col(236, 240, 248, 0.92f),
                       cur_spec.inherits_main ? "Inherits Main Menu BGM" : "Original Retail DOA4 BGM");
      c.DrawTextShadow(kInfoX + 38.0f, box_y + 74.0f, 13.5f, Col(176, 188, 208, 0.84f),
                       "Press Confirm to pick a custom track anytime.");
    }

  } else {
    // ============================================================================================
    // Page 3: PLAYLIST (and Full-Width Track Picker Sub-Mode)
    // ============================================================================================
    constexpr float kRailW = 264.0f;
    constexpr float kBrowserX = kFrameX + kRailW + 16.0f;
    constexpr float kBrowserW = kFrameW - kRailW - 16.0f;

    // ---- Left Game Selector Rail ----
    c.DrawGlassPanel(kFrameX, kBodyY, kRailW, kBodyH, 0.80f);
    c.DrawTextShadow(kFrameX + 20.0f, kBodyY + 18.0f, 13.0f, Col(198, 208, 226, 0.92f),
                     in_picker ? "SELECT GAME" : "GAMES IN POOL", true);
    dl->AddLine(c.Pt(kFrameX + 18.0f, kBodyY + 42.0f),
                c.Pt(kFrameX + kRailW - 18.0f, kBodyY + 42.0f), Col(220, 230, 246, 0.24f), 1.0f);

    float gy = kBodyY + 58.0f;
    constexpr float kGameCardH = 98.0f;
    constexpr float kGameGap = 14.0f;
    for (int i = 0; i < static_cast<int>(Game::kCount); ++i) {
      const Game g = static_cast<Game>(i);
      const bool selected_game = (state_.active_game() == g);
      const bool rail_focused = (state_.playlist_focus() == PlaylistFocus::kGames && selected_game);
      const float gx = kFrameX + 16.0f;
      const float gw = kRailW - 32.0f;
      const bool hov = c.Hovered(gx, gy, gw, kGameCardH, mp);
      const bool game_on = cfg.enabled_games[static_cast<size_t>(i)];
      const size_t imp = state_.ImportedCount(g);
      const size_t act = state_.ActiveCount(g);

      if (rail_focused) {
        c.DrawFocusBar(gx, gy, gw, kGameCardH, pulse, false);
      } else {
        c.DrawIdleRow(gx, gy, gw, kGameCardH, hov, selected_game);
      }

      const ImU32 name_col =
          rail_focused ? Col(18, 22, 32, 0.98f)
                       : (imp > 0 ? Col(244, 248, 255, 0.96f) : Col(158, 166, 182, 0.72f));
      if (rail_focused) {
        c.DrawTextPlain(gx + 18.0f, gy + 16.0f, 19.0f, name_col, jukebox::GameDisplayName(g), true);
      } else {
        c.DrawTextShadow(gx + 18.0f, gy + 16.0f, 19.0f, name_col, jukebox::GameDisplayName(g),
                         true);
      }

      if (!in_picker) {
        const char* status_txt = (imp == 0) ? "NOT IMPORTED" : (game_on ? "ON" : "OFF");
        const float stw = c.MeasureText(12.5f, status_txt, true);
        const ImU32 st_col =
            (imp == 0)
                ? (rail_focused ? Col(96, 102, 118, 0.85f) : Col(140, 148, 164, 0.70f))
                : (game_on ? (rail_focused ? Col(56, 72, 220, 0.98f) : Col(156, 176, 255, 0.98f))
                           : (rail_focused ? Col(118, 124, 138, 0.90f) : Col(162, 170, 186, 0.75f)));
        if (imp > 0) {
          dl->AddCircleFilled(c.Pt(gx + gw - stw - 24.0f, gy + 26.0f), 4.0f * c.s, st_col, 14);
        }
        c.DrawTextPlain(gx + gw - stw - 14.0f, gy + 19.0f, 12.5f, st_col, status_txt, true);

        const std::string sub =
            (imp == 0) ? "Import via Esc -> Extras"
                       : (std::to_string(act) + " / " + std::to_string(imp) + " tracks active");
        c.DrawTextPlain(gx + 18.0f, gy + 48.0f, 13.0f,
                        rail_focused ? Col(60, 70, 90, 0.92f) : Col(182, 194, 214, 0.86f), sub);

        // Subtle bottom fill bar showing enabled proportion.
        const float b0x = gx + 18.0f;
        const float b1x = gx + gw - 16.0f;
        const float by0 = gy + 76.0f;
        dl->AddRectFilled(c.Pt(b0x, by0), c.Pt(b1x, by0 + 4.0f),
                          rail_focused ? Col(20, 26, 40, 0.18f) : Col(255, 255, 255, 0.12f));
        if (imp > 0 && game_on && act > 0) {
          const float frac = static_cast<float>(act) / static_cast<float>(imp);
          dl->AddRectFilled(c.Pt(b0x, by0), c.Pt(b0x + (b1x - b0x) * frac, by0 + 4.0f),
                            rail_focused ? Col(72, 86, 232, 0.96f) : Col(126, 144, 255, 0.92f));
        }
      } else {
        const std::string sub =
            (imp == 0) ? "Not imported" : (std::to_string(imp) + " tracks available");
        c.DrawTextPlain(gx + 18.0f, gy + 50.0f, 13.5f,
                        rail_focused ? Col(60, 70, 90, 0.92f) : Col(182, 194, 214, 0.86f), sub);
      }

      if (left_click && hov) {
        ApplyStepResult(state_.ClickGameRail(g));
      }
      gy += kGameCardH + kGameGap;
    }

    // ---- Right Track Browser Panel ----
    c.DrawGlassPanel(kBrowserX, kBodyY, kBrowserW, kBodyH, 0.80f);
    const Game cur_game = state_.active_game();
    const char* game_name = jukebox::GameDisplayName(cur_game);
    const bool game_on = cfg.enabled_games[static_cast<size_t>(cur_game)];
    const size_t imported = state_.ImportedCount(cur_game);
    const size_t active_cnt = state_.ActiveCount(cur_game);

    float content_y = kBodyY + 14.0f;

    if (!in_picker) {
      // First-class controller-navigable Toolbar: [Pool: ON/OFF] [All] [Battle Defaults] [None].
      const bool tb_active = (state_.playlist_focus() == PlaylistFocus::kToolbar);
      const float tb_h = 38.0f;
      const float tb_x = kBrowserX + 18.0f;
      const float tb_w = kBrowserW - 36.0f;

      const std::string pool_lbl = std::string(game_name) + " Pool: " + (game_on ? "ON" : "OFF");
      struct TbBtn {
        ToolbarItem item;
        std::string label;
        float w;
        bool enabled;
      };
      std::array<TbBtn, 4> btns = {{
          {ToolbarItem::kPoolToggle, pool_lbl, std::max(146.0f, c.MeasureText(13.5f, pool_lbl, true) + 34.0f), true},
          {ToolbarItem::kAll, "All", 72.0f, imported > 0},
          {ToolbarItem::kBattleDefaults, "Battle Defaults", 136.0f, imported > 0},
          {ToolbarItem::kNone, "None", 78.0f, imported > 0},
      }};

      float bx = tb_x;
      for (const TbBtn& b : btns) {
        const bool focused = (tb_active && state_.toolbar_item() == b.item);
        const bool hov = b.enabled && c.Hovered(bx, content_y, b.w, tb_h, mp);

        if (focused) {
          c.DrawFocusBar(bx, content_y, b.w, tb_h, pulse, false);
        } else {
          const bool lit_pool = (b.item == ToolbarItem::kPoolToggle && game_on);
          c.DrawIdleRow(bx, content_y, b.w, tb_h, hov, lit_pool);
        }

        if (b.item == ToolbarItem::kPoolToggle) {
          const ImU32 dot = game_on ? (focused ? Col(64, 80, 232, 0.98f) : Col(142, 162, 255, 0.98f))
                                    : (focused ? Col(116, 122, 136, 0.90f) : Col(140, 148, 164, 0.68f));
          dl->AddCircleFilled(c.Pt(bx + 14.0f, content_y + tb_h * 0.5f), 4.0f * c.s, dot, 14);
          const ImU32 tc = focused ? Col(18, 22, 32, 0.98f) : Col(240, 244, 252, 0.95f);
          if (focused) {
            c.DrawTextPlain(bx + 24.0f, content_y + 11.0f, 13.5f, tc, b.label, true);
          } else {
            c.DrawTextShadow(bx + 24.0f, content_y + 11.0f, 13.5f, tc, b.label, true);
          }
        } else {
          const float lw = c.MeasureText(13.5f, b.label, true);
          const float tx = bx + (b.w - lw) * 0.5f;
          const ImU32 tc =
              !b.enabled ? Col(136, 144, 160, 0.52f)
                         : (focused ? Col(18, 22, 32, 0.98f) : Col(236, 242, 252, 0.94f));
          if (focused) {
            c.DrawTextPlain(tx, content_y + 11.0f, 13.5f, tc, b.label, true);
          } else {
            c.DrawTextShadow(tx, content_y + 11.0f, 13.5f, tc, b.label, true);
          }
        }

        if (b.enabled && left_click && hov) {
          ApplyStepResult(state_.ClickToolbar(b.item));
        }
        bx += b.w + 8.0f;
      }

      // Subtle LT hint + right-aligned active count.
      const std::string cnt_str =
          std::to_string(active_cnt) + " / " + std::to_string(imported) + " active";
      const float cw = c.MeasureText(13.5f, cnt_str, false);
      c.DrawTextShadow(tb_x + tb_w - cw, content_y + 11.5f, 13.5f, Col(192, 204, 226, 0.88f),
                       cnt_str);
      if (!tb_active && imported > 0) {
        DrawShoulderCap(c, bx + 4.0f, content_y + 8.0f, 30.0f, 22.0f, glyphs.lt, false);
      }

      content_y += tb_h + 12.0f;
      dl->AddLine(c.Pt(tb_x, content_y - 5.0f), c.Pt(tb_x + tb_w, content_y - 5.0f),
                  Col(220, 230, 246, 0.22f), 1.0f);
    } else {
      // Picker sub-header showing target & currently pinned track.
      const float ph = 34.0f;
      const float px = kBrowserX + 18.0f;
      const float pw = kBrowserW - 36.0f;
      c.DrawTextShadow(px, content_y + 7.0f, 14.5f, Col(234, 240, 252, 0.96f),
                       std::string(game_name) + " Tracks", true);
      const SlotConfig* target_slot = nullptr;
      switch (state_.picker_target()) {
        case PickerTarget::kMainMenu: target_slot = &cfg.menu_slot; break;
        case PickerTarget::kCharSelect: target_slot = &cfg.char_select_slot; break;
        case PickerTarget::kOnlineMenu: target_slot = &cfg.online_slot; break;
        case PickerTarget::kSparring: target_slot = &cfg.sparring_slot; break;
        case PickerTarget::kNone: break;
      }
      if (target_slot && target_slot->mode == SlotMode::kPinned && !target_slot->track_id.empty()) {
        const std::string cur_lbl = "Current: " + state_.FindTrackTitle(target_slot->track_id);
        const float cw = c.MeasureText(13.0f, cur_lbl);
        c.DrawTextShadow(px + pw - cw, content_y + 8.5f, 13.0f, Col(176, 192, 255, 0.94f), cur_lbl);
      }
      content_y += ph + 8.0f;
      dl->AddLine(c.Pt(px, content_y - 4.0f), c.Pt(px + pw, content_y - 4.0f),
                  Col(220, 230, 246, 0.22f), 1.0f);
    }

    // ---- Scrollable Track List ----
    const float list_x = kBrowserX + 18.0f;
    const float list_w = kBrowserW - 36.0f;
    const float list_h = (kBodyY + kBodyH - 14.0f) - content_y;
    const auto tracks = state_.TracksFor(cur_game);

    if (imported == 0) {
      const std::string line1 = "No " + std::string(game_name) + " music imported yet.";
      const std::string line2 = "Open Esc -> Extras to import tracks from your game files.";
      const float w1 = c.MeasureText(18.0f, line1, true);
      const float w2 = c.MeasureText(14.0f, line2, false);
      c.DrawTextShadow(list_x + (list_w - w1) * 0.5f, content_y + list_h * 0.40f, 18.0f,
                       Col(234, 240, 252, 0.94f), line1, true);
      c.DrawTextShadow(list_x + (list_w - w2) * 0.5f, content_y + list_h * 0.40f + 30.0f, 14.0f,
                       Col(182, 194, 214, 0.84f), line2);
    } else {
      const size_t gi = static_cast<size_t>(cur_game);
      const int focus_idx = state_.track_cursor(cur_game);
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

      const float bar_w = (max_scroll > 0.5f) ? 6.0f : 0.0f;
      const float row_w = list_w - (bar_w > 0.0f ? (bar_w + 8.0f) : 0.0f);

      std::string assigned_picker_id;
      if (in_picker) {
        switch (state_.picker_target()) {
          case PickerTarget::kMainMenu:
            if (cfg.menu_slot.mode == SlotMode::kPinned) assigned_picker_id = cfg.menu_slot.track_id;
            break;
          case PickerTarget::kCharSelect:
            if (cfg.char_select_slot.mode == SlotMode::kPinned) {
              assigned_picker_id = cfg.char_select_slot.track_id;
            }
            break;
          case PickerTarget::kOnlineMenu:
            if (cfg.online_slot.mode == SlotMode::kPinned) {
              assigned_picker_id = cfg.online_slot.track_id;
            }
            break;
          case PickerTarget::kSparring:
            if (cfg.sparring_slot.mode == SlotMode::kPinned) {
              assigned_picker_id = cfg.sparring_slot.track_id;
            }
            break;
          case PickerTarget::kNone: break;
        }
      }

      dl->PushClipRect(c.Pt(list_x - 4.0f, content_y - 2.0f),
                       c.Pt(list_x + list_w + 4.0f, content_y + list_h + 2.0f), true);

      for (int i = 0; i < static_cast<int>(tracks.size()); ++i) {
        const float ry = content_y + i * kTrackRowH - scroll_y_[gi];
        if (ry + kTrackRowH < content_y - 2.0f || ry > content_y + list_h + 2.0f) continue;

        const TrackInfo& t = tracks[static_cast<size_t>(i)];
        const bool focused =
            (state_.playlist_focus() == PlaylistFocus::kTracks && focus_idx == i);
        const float vis_y0 = std::max(ry, content_y);
        const float vis_y1 = std::min(ry + kTrackRowH, content_y + list_h);
        const bool hovered = (vis_y1 > vis_y0) && c.Hovered(list_x, vis_y0, row_w, vis_y1 - vis_y0, mp);
        const bool checked = t.available && jukebox::IsTrackEnabled(cfg, t);
        const bool is_playing = (have_now_playing_ && now_playing_id_ == t.id);

        if (focused) {
          c.DrawFocusBar(list_x, ry + 2.0f, row_w, kTrackRowH - 4.0f, pulse, false);
        } else if (hovered) {
          dl->AddRectFilled(c.Pt(list_x, ry + 2.0f), c.Pt(list_x + row_w, ry + kTrackRowH - 2.0f),
                            Col(255, 255, 255, 0.12f));
        } else if ((i & 1) == 0) {
          dl->AddRectFilled(c.Pt(list_x, ry + 2.0f), c.Pt(list_x + row_w, ry + kTrackRowH - 2.0f),
                            Col(255, 255, 255, 0.035f));
        }

        // Clean DOA4 luminous enable indicator (or picker radio indicator).
        const float ind_cx = list_x + 24.0f;
        const float ind_cy = ry + kTrackRowH * 0.5f;
        if (in_picker) {
          const bool is_assigned = (!assigned_picker_id.empty() && assigned_picker_id == t.id);
          dl->AddCircle(c.Pt(ind_cx, ind_cy), 6.5f * c.s,
                        focused ? Col(44, 58, 176, 0.92f)
                                : (is_assigned ? Col(142, 162, 255, 0.98f)
                                               : Col(198, 210, 230, 0.58f)),
                        18, std::max(1.2f, 1.4f * c.s));
          if (is_assigned || focused) {
            dl->AddCircleFilled(c.Pt(ind_cx, ind_cy), 3.4f * c.s,
                                focused ? Col(64, 80, 232, 0.96f) : Col(152, 172, 255, 0.98f), 14);
          }
        } else {
          const float dim = (game_on && t.available) ? 1.0f : 0.45f;
          const float hs = 8.5f;
          const ImVec2 p0 = c.Pt(ind_cx - hs, ind_cy - hs);
          const ImVec2 p1 = c.Pt(ind_cx + hs, ind_cy + hs);
          if (checked) {
            dl->AddRectFilled(p0, p1,
                              focused ? Col(72, 86, 232, 0.96f * dim)
                                      : Col(114, 132, 255, 0.88f * dim),
                              2.0f * c.s);
            dl->AddRect(p0, p1, Col(246, 250, 255, 0.85f * dim), 2.0f * c.s, 0, 1.0f);
            dl->AddLine(c.Pt(ind_cx - 4.5f, ind_cy + 0.5f), c.Pt(ind_cx - 1.0f, ind_cy + 4.2f),
                        Col(255, 255, 255, 0.98f * dim), std::max(1.8f, 2.0f * c.s));
            dl->AddLine(c.Pt(ind_cx - 1.0f, ind_cy + 4.2f), c.Pt(ind_cx + 5.0f, ind_cy - 4.0f),
                        Col(255, 255, 255, 0.98f * dim), std::max(1.8f, 2.0f * c.s));
          } else {
            dl->AddRect(p0, p1,
                        focused ? Col(40, 48, 66, 0.72f * dim) : Col(200, 212, 232, 0.46f * dim),
                        2.0f * c.s, 0, std::max(1.1f, 1.2f * c.s));
          }
        }

        // Right-aligned duration / live playback timer + animated equalizer bars.
        float right_cursor = list_x + row_w - (is_playing ? 42.0f : 16.0f);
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
          const float dw = c.MeasureText(13.0f, dur_txt, is_playing);
          dur_x = right_cursor - dw;
          right_cursor = dur_x - 16.0f;
        }

        // Clean title + single understated metadata line.
        const float title_x = list_x + 48.0f;
        const float title_max_w = std::max(0.0f, right_cursor - title_x);
        const ImU32 title_col =
            focused ? (t.available ? Col(18, 22, 32, 0.98f) : Col(88, 94, 108, 0.85f))
                    : (t.available ? (checked || in_picker ? Col(244, 248, 255, 0.96f)
                                                           : Col(178, 188, 206, 0.80f))
                                   : Col(130, 138, 152, 0.52f));
        const ImU32 sub_col = focused ? Col(66, 76, 98, 0.92f) : Col(166, 178, 200, 0.78f);

        const std::string title_disp = c.FitText(15.5f, t.title, title_max_w, focused);
        const std::string sub_line = TrackSubtitleLine(t);
        const float ty = sub_line.empty() ? (ry + 15.0f) : (ry + 7.5f);
        if (focused) {
          c.DrawTextPlain(title_x, ty, 15.5f, title_col, title_disp, true);
        } else {
          c.DrawTextShadow(title_x, ty, 15.5f, title_col, title_disp, false);
        }
        if (!sub_line.empty()) {
          c.DrawTextPlain(title_x, ry + 27.0f, 12.0f, sub_col,
                          c.FitText(12.0f, sub_line, title_max_w));
        }

        if (!dur_txt.empty()) {
          const ImU32 dur_col =
              focused ? (is_playing ? Col(46, 62, 198, 0.98f) : Col(58, 68, 88, 0.90f))
                      : (is_playing ? Col(172, 190, 255, 0.98f) : Col(176, 188, 210, 0.84f));
          c.DrawTextPlain(dur_x, ry + 16.5f, 13.0f, dur_col, dur_txt, is_playing);
        }

        if (is_playing) {
          c.DrawEqBars(list_x + row_w - 32.0f, ry + 14.0f, 18.0f, 18.0f, true, now_sec, focused);
        }

        if (hovered && (left_click || right_click)) {
          ApplyStepResult(state_.ClickTrack(i, /*right_click_preview=*/right_click));
          if (close_posted_) {
            dl->PopClipRect();
            ImGui::End();
            return;
          }
        }
      }
      dl->PopClipRect();

      // Slim minimalist chrome scrollbar thumb.
      if (max_scroll > 0.5f) {
        const float sb_x = list_x + list_w - bar_w;
        dl->AddRectFilled(c.Pt(sb_x, content_y), c.Pt(sb_x + bar_w, content_y + list_h),
                          Col(255, 255, 255, 0.10f), 3.0f * c.s);
        const float thumb_h = std::max(32.0f, list_h * (list_h / total_h));
        const float thumb_y = content_y + (list_h - thumb_h) * (scroll_y_[gi] / max_scroll);
        dl->AddRectFilled(c.Pt(sb_x + 1.0f, thumb_y), c.Pt(sb_x + bar_w - 1.0f, thumb_y + thumb_h),
                          Col(214, 224, 244, 0.78f), 2.5f * c.s);
      }
    }
  }

  // ==============================================================================================
  // 3. CALM CONTEXTUAL FOOTER PROMPT BAR
  // ==============================================================================================
  c.DrawGlassPanel(kFrameX, kFooterY, kFrameW, kFooterH, 0.84f);
  const float cy = kFooterY + kFooterH * 0.5f;
  float px = kFrameX + 20.0f;
  const bool white = glyphs.white_discs;

  auto draw_back_prompt = [&](const char* label) {
    const float start_x = px;
    const float w = DrawFooterPrompt(c, px, cy, glyphs.b, true, glyphs.col_b, white, label);
    const float hit_w = std::max(0.0f, w - 14.0f);
    const bool hov = c.Hovered(start_x - 4.0f, kFooterY + 5.0f, hit_w + 8.0f, kFooterH - 10.0f, mp);
    if (hov) {
      dl->AddRect(c.Pt(start_x - 4.0f, kFooterY + 5.0f),
                  c.Pt(start_x + hit_w + 4.0f, kFooterY + kFooterH - 5.0f),
                  Col(220, 232, 252, 0.55f), 3.0f * c.s, 0, 1.0f);
    }
    if (left_click && hov) ApplyStepResult(state_.HandleAction(Action::kCancel));
    px += w;
  };

  if (in_picker) {
    px += DrawFooterPrompt(c, px, cy, glyphs.a, true, glyphs.col_a, white, "Assign Track");
    px += DrawFooterPrompt(c, px, cy, glyphs.x, true, glyphs.col_x, white, "Preview");
    px += DrawFooterPrompt(c, px, cy, glyphs.lb, false, 0, true, "Switch Game");
    draw_back_prompt("Back");
  } else if (state_.page() == Page::kModes) {
    px += DrawFooterPrompt(c, px, cy, glyphs.a, true, glyphs.col_a, white, "Change");
    if (!state_.previewing_track_id().empty()) {
      px += DrawFooterPrompt(c, px, cy, glyphs.x, true, glyphs.col_x, white, "Stop Preview");
    }
    px += DrawFooterPrompt(c, px, cy, glyphs.lb, false, 0, true, "Switch Tab");
    draw_back_prompt("Save & Close");
  } else if (state_.page() == Page::kScreens) {
    px += DrawFooterPrompt(c, px, cy, glyphs.a, true, glyphs.col_a, white, "Pick Track");
    px += DrawFooterPrompt(c, px, cy, glyphs.x, true, glyphs.col_x, white, "Preview");
    px += DrawFooterPrompt(c, px, cy, glyphs.lb, false, 0, true, "Switch Tab");
    draw_back_prompt("Save & Close");
  } else if (state_.playlist_focus() == PlaylistFocus::kToolbar) {
    px += DrawFooterPrompt(c, px, cy, glyphs.a, true, glyphs.col_a, white, "Apply");
    px += DrawFooterPrompt(c, px, cy, glyphs.lt, false, 0, true, "Back to Tracks");
    px += DrawFooterPrompt(c, px, cy, glyphs.lb, false, 0, true, "Switch Tab");
    draw_back_prompt("Save & Close");
  } else if (state_.playlist_focus() == PlaylistFocus::kGames) {
    px += DrawFooterPrompt(c, px, cy, glyphs.a, true, glyphs.col_a, white, "Pool ON/OFF");
    px += DrawFooterPrompt(c, px, cy, glyphs.lt, false, 0, true, "Bulk Select");
    px += DrawFooterPrompt(c, px, cy, glyphs.lb, false, 0, true, "Switch Tab");
    draw_back_prompt("Save & Close");
  } else {
    px += DrawFooterPrompt(c, px, cy, glyphs.a, true, glyphs.col_a, white, "Toggle Track");
    px += DrawFooterPrompt(c, px, cy, glyphs.x, true, glyphs.col_x, white, "Preview");
    px += DrawFooterPrompt(c, px, cy, glyphs.y, true, glyphs.col_y, white, "Pool ON/OFF");
    px += DrawFooterPrompt(c, px, cy, glyphs.lt, false, 0, true, "All / Defaults / None");
    draw_back_prompt("Save & Close");
  }

  if (!status_flash_.empty() && now_sec < status_flash_until_) {
    const float sw = c.MeasureText(13.5f, status_flash_, true);
    c.DrawTextShadow(kFrameX + kFrameW - sw - 22.0f, cy - 8.0f, 13.5f, Col(184, 198, 255, 0.98f),
                     status_flash_, true);
  }

  ImGui::End();
}

}  // namespace doa4::jukebox_ui
