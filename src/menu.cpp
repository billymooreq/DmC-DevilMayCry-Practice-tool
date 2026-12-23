// The tool's menu (v0.11 look: a list like a debug menu), the "Practice Tool Active" label and the enemy health
// numbers. The widgets are in ui.cpp; rules: ui_guidelines.md.
#include "menu.h"
#include "savestate.h"

#include "camera.h"

#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <functional>
#include <map>
#include <cmath>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "compat.h"
#include "config.h"
#include "cpsets.h"
#include "damagelog.h"
#include "devtools.h"
#include "enemies.h"
#include "features.h"
#include "hotkeys.h"
#include "imgui.h"
#include "imgui_internal.h"  // BringWindowToDisplayFront: the KEY BINDINGS window stays above the menu
#include "input.h"
#include "log.h"
#include "nav.h"
#include "realcp.h"
#include "saveslots.h"
#include "state.h"
#include "steam_guard.h"
#include "ue3/dumper.h"
#include "ue3/engine.h"
#include "ue3/ue3.h"
#include "ui.h"
#include "unlock.h"
#include "util.h"
#include "updater.h"
#include "version.h"
#include "speedrun.h"
#include "inputdisp.h"
#include "tricktiming.h"
#include "evadetiming.h"
#include "timers.h"
#include "visuals.h"
#include "window_mode.h"
#include "d3d9_hook.h"

namespace menu {
namespace {

using ui::Btn;
using ui::BtnKind;
using ui::P;
using ui::RowOpt;

// "Practice Tool Active": fixed by the user's choice, not configurable. Label centre in fractions of the
// centred 16:9 area of the screen (on 21:9 it stays next to the weapon HUD instead of drifting to the edge),
// size relative to that area's height (base 30 px at 1080 lines x 0.83).
constexpr float kOverlayX = 0.148f, kOverlayY = 0.910f, kOverlayScale = 0.83f, kOverlayBasePx = 30.0f;
// Menu window at zoom 1, css px (x kBoost at 1080p). #38: every tab has its own size - Cheats / Visuals (two columns) are
// kWideW wide, the others kNarrowW, and the window is as high as the tab needs (kBaseH at most; more scrolls). The text
// is the same size on every tab: the config keeps the width of a narrow tab (winW), and that is the zoom.
constexpr float kWideW = 880.0f, kNarrowW = 560.0f, kBaseH = 600.0f;
constexpr float kZoomMin = 0.6f, kZoomMax = 2.0f;
bool WideTab(const std::string& tab) { return tab == "Cheats" || tab == "Visuals"; }
float ScreenBase(const ImVec2& ds) { return std::min(3.0f, std::max(0.6f, ds.y / 1080.0f)) * ui::kBoost; }  // zoom 1
float SavedZoom(const ImVec2& ds) {
  if (g_cfg.winW <= 0) return 1.0f;
  return std::max(kZoomMin, std::min(kZoomMax, g_cfg.winW * ds.x / (kNarrowW * ScreenBase(ds))));
}
// The player drags the window on this tab to css px (at zoom 1): the text grows and shrinks with it. The two-column tabs
// made narrower first keep the text (the columns become one, `wide` = their width in css of the text), then shrink it.
void ZoomFromWidth(const std::string& tab, float css, float saved, float* zoom, float* wide) {
  float z = css / kNarrowW;
  if (WideTab(tab)) {
    float low = std::min(saved, 0.9f);
    if (css >= kWideW * low) z = css / kWideW, *wide = kWideW;
    else if (css >= kNarrowW * low) z = low, *wide = css / low > kWideW * 0.98f ? kWideW : css / low;
    else *wide = kNarrowW;
  }
  *zoom = std::max(kZoomMin, std::min(kZoomMax, z));
}
constexpr const char* kGitHub = "https://github.com/billymooreq/DmC-DevilMayCry-Practice-tool";
const char* const kTabs[] = {"Cheats", "Practice", "Enemies", "Visuals", "Save states", "Runs", "Unlocks", "Saves",
                             "Hotkeys", "Settings", "Dev"};
constexpr int kTabCount = (int)(sizeof kTabs / sizeof kTabs[0]);  // the last one (Dev) only with "Show Dev tab"

std::atomic<bool> g_forceDetails{false};  // autorun: open Details / Edit points / Share for screenshots
std::mutex g_mu;                          // g_tab, g_toast, g_rows
std::string g_tab = "Cheats";  // the first tab; remembered by name for this session only
std::string g_toast;
ULONGLONG g_toastAt = 0;
float g_dragZoom = 0;  // the zoom while the player drags an edge of the menu window (0 = the saved one)
bool g_candy = false;  // the Easter egg in About
std::atomic<int> g_winRect[4] = {0, 0, 0, 0};
std::atomic<float> g_winSet[4] = {-1, -1, -1, -1};  // autorun ui_win: x y w h as fractions of the screen

// The 16:9 rectangle centred on the screen (letterboxed on 16:10, pillarboxed on 21:9).
void Rect169(const ImVec2& d, ImVec2& origin, ImVec2& size) {
  if (d.x / d.y > 16.0f / 9.0f) {
    size = ImVec2(d.y * 16.0f / 9.0f, d.y);
    origin = ImVec2((d.x - size.x) * 0.5f, 0);
  } else {
    size = ImVec2(d.x, d.x * 9.0f / 16.0f);
    origin = ImVec2(0, (d.y - size.y) * 0.5f);
  }
}

std::atomic<int> g_labelState{0};
std::atomic<unsigned> g_drawnFrames{0};

void DrawOverlay() {
  ++g_drawnFrames;
  if (!features::OverlaySticky()) {
    g_labelState = 0;
    return;
  }
  if (g_cfg.labelLoadingOnly && !timers::LabelMoment()) {  // #30: never in gameplay with that setting
    g_labelState = 1;
    return;
  }
  g_labelState = 2;
  ImGuiIO& io = ImGui::GetIO();
  if (io.DisplaySize.x <= 0 || io.DisplaySize.y <= 0) return;
  ImDrawList* dl = ImGui::GetForegroundDrawList();
  ImFont* font = ui::Overlay();
  ImVec2 o, r;
  Rect169(io.DisplaySize, o, r);
  float px = kOverlayBasePx * kOverlayScale * r.y / 1080.0f;
  const char* text = "Practice Tool Active";
  ImVec2 size = font->CalcTextSizeA(px, FLT_MAX, 0.0f, text);
  ImVec2 pos(std::floor(o.x + r.x * kOverlayX - size.x * 0.5f), std::floor(o.y + r.y * kOverlayY - size.y * 0.5f));
  // Black outline (8 directions) + soft drop shadow: readable on bright snow, red demons and dark caves alike.
  float t = std::max(1.0f, std::round(px / 14.0f));
  dl->AddText(font, px, ImVec2(pos.x + t * 1.5f, pos.y + t * 1.5f), IM_COL32(0, 0, 0, 140), text);
  for (int dx = -1; dx <= 1; ++dx)
    for (int dy = -1; dy <= 1; ++dy)
      if (dx || dy) dl->AddText(font, px, ImVec2(pos.x + dx * t, pos.y + dy * t), IM_COL32(0, 0, 0, 230), text);
  dl->AddText(font, px, pos, IM_COL32(235, 40, 40, 255), text);
}

void Say(const std::string& s) { Toast(s); }

// #29: a short message on the game screen while the menu is closed (save states: "Saved to slot 2" / why not).
std::mutex g_noticeMu;
std::string g_notice;
bool g_noticeOk = true;
ULONGLONG g_noticeAt = 0;

void DrawNotice() {
  std::string text;
  bool ok;
  ULONGLONG age;
  if (!g_cfg.saveStateNotices) return;  // Save states tab: "Show messages on screen" (user, #29)
  {
    std::lock_guard<std::mutex> lk(g_noticeMu);
    age = GetTickCount64() - g_noticeAt;
    if (g_notice.empty() || age > 2600) return;
    text = g_notice;
    ok = g_noticeOk;
  }
  ImGuiIO& io = ImGui::GetIO();
  if (io.DisplaySize.x <= 0 || io.DisplaySize.y <= 0) return;
  float a = age > 2200 ? (2600 - age) / 400.0f : 1.0f;
  ImVec2 o, r;
  Rect169(io.DisplaySize, o, r);
  float sc = r.y / 1080.0f * ui::kBoost;
  // user (#29): small, in the very top left corner of the screen
  float px = 11 * sc, padX = 8 * sc, padY = 4 * sc, bar = std::max(2.0f, std::round(2 * sc));
  ImVec2 ts = ui::Measure(ui::F::MonoBold, px, text.c_str());
  float w = ts.x + padX * 2 + bar, h = px + padY * 2;
  ImVec2 p0(0, 0);  // flush in the screen's own corner (also on 21:9 / 16:10), clear of the portrait
  ImDrawList* dl = ImGui::GetForegroundDrawList();
  auto A = [&](int alpha) { return (ImU32)(std::max(0, std::min(255, (int)(alpha * a))) << 24); };
  dl->AddRectFilled(p0, ImVec2(p0.x + w, p0.y + h), (ui::kWindowBg & 0x00FFFFFF) | A(230));
  dl->AddRectFilled(p0, ImVec2(p0.x + bar, p0.y + h), ((ok ? ui::kOk : ui::kErr) & 0x00FFFFFF) | A(255));
  ui::Text(dl, ui::F::MonoBold, px, ImVec2(p0.x + bar + padX, p0.y + padY), (ui::kWhite & 0x00FFFFFF) | A(255),
           text.c_str());
}

// ------------------------------------------------------------------ binds
// Every bind that is used twice (features, presets, menu key) is shown in red.
std::set<const hotkeys::Bind*> g_conflicts;

void ComputeConflicts() {
  g_conflicts.clear();
  auto lk = features::Lock();
  features::Data& d = features::D();
  std::vector<const hotkeys::Bind*> all;
  for (size_t i = 0; i < d.binds.size() && i < features::All().size(); ++i)
    if (!features::All()[i]->noBind) all.push_back(&d.binds[i]);
  for (const auto& p : d.presets) all.push_back(&p.bind);
  all.push_back(&g_cfg.menuKey);
  for (size_t i = 0; i < all.size(); ++i) {
    if (all[i]->Empty()) continue;
    for (size_t k = i + 1; k < all.size(); ++k)
      if (hotkeys::Overlaps(*all[i], *all[k])) {
        g_conflicts.insert(all[i]);
        g_conflicts.insert(all[k]);
      }
  }
}

ui::KeyState KeyStateOf(const hotkeys::Bind* b) {
  if (hotkeys::CaptureTarget() == b) return ui::KeyState::Waiting;
  if (b->Empty()) return ui::KeyState::None;
  return g_conflicts.count(b) ? ui::KeyState::Conflict : ui::KeyState::Set;
}

// A key row: Bind starts capturing into *b (any key with modifiers, or a gamepad combination; Esc cancels).
void BindRow(const char* id, const char* label, const char* group, hotkeys::Bind* b, bool canClear,
             const std::string& desc) {
  int r = ui::KeyRow(id, label, group, hotkeys::Text(*b), KeyStateOf(b), canClear, desc);
  if (r == 1) {
    if (hotkeys::CaptureTarget() == b)
      hotkeys::CancelCapture();
    else
      hotkeys::BeginCapture(b);
  } else if (r == 2) {
    *b = {};
    features::MarkDirty();
  }
}

// ---- the bindable features each tab draws, in order: (group heading, id) of the last frame it was drawn. The
// autorun check "bindlayout" compares this with kBindLayout (the order of the KEY BINDINGS window). Render thread.
std::string g_drawTab;
std::map<std::string, std::vector<std::pair<std::string, std::string>>> g_seen;
void Seen(const char* id) {
  if (g_drawTab.empty()) return;
  auto& v = g_seen[g_drawTab];
  for (const auto& x : v)
    if (x.second == id) return;
  v.push_back({ui::CurrentGroup(), id});
}

// ------------------------------------------------------------------ feature rows
const char* kNotInMission = "in a mission only";

std::string Unit(const char* fmt) {
  if (!fmt) return "";
  if (strchr(fmt, 'x')) return "\xC3\x97";
  if (strstr(fmt, " m/s")) return " m/s";
  if (strstr(fmt, " m")) return " m";
  if (strstr(fmt, " s")) return " s";
  return "";
}

ui::NumSpec SpecOf(const features::ParamDef& d) {
  ui::NumSpec n;
  n.min = d.min;
  n.max = d.max;
  n.step = d.step;
  n.def = d.def;
  n.hardMax = d.hardMax;
  n.unit = Unit(d.fmt);
  n.integer = d.fmt && strstr(d.fmt, "%.0f");
  return n;
}

// Hint text of a feature: its help, why it is not working right now, the preset that keeps it on.
std::string FeatDesc(const features::Feature* f, const features::View& v, const char* extra = nullptr) {
  std::string d = extra ? extra : f->help;
  if (features::Feature* w = features::LockedBy(f->id))
    d += std::string("\n") + w->name + " has priority: turn it off to use this.";
  else if (v.on && !v.applied && !v.why.empty())
    d += "\nOn, " + v.why + ".";
  if (v.viaPreset) d += "\nOn because a preset is on (Hotkeys tab).";
  return d;
}

constexpr const char* kSpeedrunLock = "[Speedrun mode]";
const char* kSpeedrunWhy = "off in Speedrun mode (turn SPEEDRUN off at the top of the menu)";
// Speedrun mode: the SPEEDRUN switch in the header (#35) and the row on the Runs tab are the same switch.
const char* kSpeedrunHelp =
    "Turn it on before you record a run for the leaderboard. All cheats turn off and stay locked, and "
    "\"Practice Tool Active\" goes away. Turn it off to use cheats again. Timers always work.";
void SwitchSpeedrun() {
  if (features::SpeedrunMode()) speedrun::Leave();
  else speedrun::GoLegit();
}

RowOpt FeatOpt(const features::Feature* f, const features::View& v, bool sub = false, const char* desc = nullptr) {
  RowOpt o;
  o.sub = sub;
  o.desc = FeatDesc(f, v, desc);
  if (features::SpeedrunMode() && features::IsCheat(f)) {
    o.locked = true;
    o.lockText = kSpeedrunLock;
    o.desc += "\nOff in Speedrun mode: turn SPEEDRUN off at the top of the menu to use this.";
  } else if (features::Feature* w = features::LockedBy(f->id)) {
    o.locked = true;
    o.lockText = std::string("[") + w->name + " has priority]";
  }
  return o;
}

void FeatToggle(const char* id, const char* label = nullptr) {
  Seen(id);
  features::Feature* f = features::Find(id);
  if (!f) return;
  features::View v = features::Get(id);
  if (ui::Toggle(id, label ? label : f->name, v.on, FeatOpt(f, v))) features::ToggleManual(id);
}

// An option of a feature (a 0/1 parameter): changes how it works, does not turn it on.
void FeatOption(const char* id, int k, const char* label = nullptr) {
  features::Feature* f = features::Find(id);
  if (!f || k >= (int)f->params.size()) return;
  const features::ParamDef& d = f->params[k];
  features::View v = features::Get(id);
  RowOpt o = FeatOpt(f, v, true, d.help ? d.help : "");
  if (o.locked && o.lockText != kSpeedrunLock) o.lockText = "[locked]";
  bool on = v.manualP[k] != 0;
  if (ui::Toggle((std::string(id) + "#" + std::to_string(k)).c_str(), label ? label : d.label, on, o))
    features::SetParam(id, k, on ? 0.0f : 1.0f);
}

// A number: the feature's own value (multipliers: the value is the switch) or a nested setting.
void FeatNumber(const char* id, int k, const char* label = nullptr, bool sub = false) {
  Seen(id);
  features::Feature* f = features::Find(id);
  if (!f || k >= (int)f->params.size()) return;
  const features::ParamDef& d = f->params[k];
  features::View v = features::Get(id);
  RowOpt o = FeatOpt(f, v, sub, sub ? (d.help ? d.help : "") : nullptr);
  float val = v.manualP[k];
  bool hot = f->autoOn ? v.on : std::fabs(val - d.def) > 1e-4f;
  if (f->autoOn && v.viaPreset) val = v.p[k];
  if (ui::Number((std::string(id) + "#" + std::to_string(k)).c_str(), label ? label : f->name, &val, SpecOf(d), hot, o))
    features::SetParam(id, k, val);
}

void FeatModes(const char* id) {
  Seen(id);
  features::Feature* f = features::Find(id);
  if (!f || f->params.empty()) return;
  features::View v = features::Get(id);
  bool toggled = false;
  int cur = (int)(v.manualP[0] + 0.5f);
  int m = ui::Modes(id, f->name, f->params[0].choices, cur, v.on, FeatOpt(f, v), &toggled);
  if (m >= 0) features::SetParam(id, 0, (float)m);
  if (toggled) features::ToggleManual(id);
}

// Why an action button is grey ("" = it can run).
std::string ActionWhy(const char* id, const std::string& extra = {}) {
  features::Feature* f = features::Find(id);
  if (!f) return "not available";
  if (features::SpeedrunMode() && features::IsCheat(f)) return kSpeedrunWhy;
  std::string w = f->Blocked();
  return w.empty() ? extra : w;
}

Btn ActionBtn(const char* id, const char* label, BtnKind kind = BtnKind::Normal, const std::string& extraWhy = {},
              const char* desc = nullptr) {
  Seen(id);
  features::Feature* f = features::Find(id);
  Btn b;
  b.label = label;
  b.desc = desc ? desc : f ? f->help : "";
  b.why = ActionWhy(id, extraWhy);
  b.kind = b.why.empty() ? kind : BtnKind::Disabled;
  return b;
}

// A clicked action button: run it, or say in the status line why it cannot run now.
void RunAction(const char* id, const Btn& b) {
  if (b.kind == BtnKind::Disabled) {
    std::string w = b.why;
    if (!w.empty()) w[0] = (char)toupper((unsigned char)w[0]);
    Say(b.label + ": " + w);
    return;
  }
  features::Trigger(id);
}

// ------------------------------------------------------------------ Cheats tab
// TIMING (#34, #36; one group since #38, Visuals tab), first part: Vergil's super jump / super dash. Grey with
// "[Vergil only]" while somebody else is played.
void TrickTimingRows() {
  const char* id = "trick_timing";
  Seen(id);
  features::Feature* f = features::Find(id);
  if (!f) return;
  features::View v = features::Get(id);
  auto opt = [&](bool sub, const char* desc = nullptr) {
    RowOpt o = FeatOpt(f, v, sub, desc);
    if (!o.locked && tricktiming::NotVergil()) {
      o.locked = true;
      o.lockText = "[Vergil only]";
      if (!sub) o.desc += "\nPlay Vergil's Downfall to use this.";
    }
    return o;
  };
  if (ui::Toggle(id, f->name, v.on, opt(false))) features::ToggleManual(id);
  tricktiming::Options o = tricktiming::GetOptions();
  bool ch = false;
  ui::NumSpec n;
  n.min = 0.5f, n.max = 2.0f, n.step = 0.1f, n.def = 1.0f, n.hardMax = 2.0f, n.unit = "\xC3\x97";
  ch |= ui::Number("ttsize", "Size", &o.size, n, std::fabs(o.size - 1.0f) > 1e-3f, opt(true, "Size of the timing bar."));
  auto percent = [&](const char* rid, const char* label, float* v, float min, float def, const char* desc) {
    float p = std::round(*v * 100.0f);
    ui::NumSpec s;
    s.min = min, s.max = 100, s.step = 10, s.def = def, s.hardMax = 100, s.integer = true, s.unit = "%";
    if (ui::Number(rid, label, &p, s, std::fabs(p - def) > 0.5f, opt(true, desc))) *v = p / 100.0f, ch = true;
  };
  percent("ttwidth", "Width", &o.width, 30, 60, "How much of the screen the bar takes. 100% = all across the screen.");
  percent("ttsound", "Sound", &o.sound, 0, 50,
          "Volume. A beep on each green window, with two quiet ticks counting to the second one: press on the last beep. "
          "0% = no sound.");
  n = {};
  n.min = -150, n.max = 150, n.step = 5, n.def = 0, n.hardMax = 150, n.integer = true, n.unit = " ms";
  float off = (float)o.offset;
  if (ui::Number("ttoffset", "Offset", &off, n, o.offset != 0,
                 opt(true, "For the beeps only. Always late by ear? More: they come earlier. Always early? Less. "
                           "Calibrate sets it for you.")))
    o.offset = (int)std::lround(off), ch = true;
  if (ui::Toggle("ttexact", "Green always counts", o.exact,
                 opt(true, "Helps you: a press in the green is always a super jump or a super dash. Off = like the normal game: "
                           "there it is partly luck, a press in the green often misses by a frame.")))
    o.exact = !o.exact, ch = true;
  n = {};
  n.min = 5, n.max = 20, n.step = 1, n.def = 10, n.hardMax = 20, n.integer = true;
  float hist = (float)o.history;
  if (ui::Number("tthist", "History", &hist, n, o.history != 10, opt(true, "How many of the last tries are shown and counted in the percent.")))
    o.history = (int)std::lround(hist), ch = true;
  percent("ttbg", "Background", &o.bg, 0, 60, "A dark box behind the bar: 0% = none, 100% = black.");
  if (ch) tricktiming::SetOptions(o);
  Btn cal;
  int got = 0;
  const bool calOn = tricktiming::Calibrating(&got);
  cal.label = calOn ? "Calibrate: " + std::to_string(got) + "/10" : "Calibrate";
  cal.desc = "Ten beeps: press your Trick Up button on each one. Sets Offset, so that the beeps fit you.";
  if (!v.on || tricktiming::NotVergil()) cal.kind = BtnKind::Disabled, cal.why = "turn Super jump / dash timing on and play as Vergil";
  std::vector<Btn> b = {ActionBtn("trick_timing_clear", "Clear"), ActionBtn("trick_timing_reset_position", "Reset position"), cal};
  int c = ui::Buttons("ttbtn", b);
  if (c == 2 && !calOn && cal.kind != BtnKind::Disabled) tricktiming::Calibrate();
  if (c == 0) tricktiming::Clear();
  else if (c == 1) tricktiming::ResetPosition();
}

// TIMING, second part (#36): a countdown to the next hit with the Demon Evade window.
void EvadeTimingRows() {
  FeatToggle("evade_timing");
  evadetiming::Options o = evadetiming::GetOptions();
  bool ch = false;
  auto opt = [](const char* desc) {
    RowOpt r;
    r.sub = true;
    r.desc = desc;
    return r;
  };
  ui::NumSpec n;
  n.min = 0.5f, n.max = 2.0f, n.step = 0.1f, n.def = 1.0f, n.hardMax = 2.0f, n.unit = "\xC3\x97";
  ch |= ui::Number("etsize", "Size", &o.size, n, std::fabs(o.size - 1.0f) > 1e-3f, opt("Size of the evade bar."));
  auto percent = [&](const char* rid, const char* label, float* v, float min, float def, const char* desc) {
    float p = std::round(*v * 100.0f);
    ui::NumSpec s;
    s.min = min, s.max = 100, s.step = 10, s.def = def, s.hardMax = 100, s.integer = true, s.unit = "%";
    if (ui::Number(rid, label, &p, s, std::fabs(p - def) > 0.5f, opt(desc))) *v = p / 100.0f, ch = true;
  };
  percent("etwidth", "Width", &o.width, 30, 40, "How much of the screen the bar takes. 100% = all across the screen.");
  percent("etsound", "Sound", &o.sound, 0, 50, "Volume. Two quiet ticks, then a beep: evade on the beep. 0% = no sound.");
  n = {};
  n.min = 5, n.max = 20, n.step = 1, n.def = 10, n.hardMax = 20, n.integer = true;
  float hist = (float)o.history;
  if (ui::Number("ethist", "History", &hist, n, o.history != 10, opt("How many of the last tries are shown and counted in the percent.")))
    o.history = (int)std::lround(hist), ch = true;
  percent("etbg", "Background", &o.bg, 0, 60, "A dark box behind the bar: 0% = none, 100% = black.");
  if (ch) evadetiming::SetOptions(o);
  std::vector<Btn> b = {ActionBtn("evade_timing_clear", "Clear"), ActionBtn("evade_timing_reset_position", "Reset position")};
  int c = ui::Buttons("etbtn", b);
  if (c == 0) evadetiming::Clear();
  else if (c == 1) evadetiming::ResetPosition();
}

void TabCheats() {
  ui::BeginColumns("##cheats");
  ui::Group("Player");
  FeatToggle("inf_hp");
  FeatToggle("ohko_player");
  FeatOption("ohko_player", 0);
  FeatToggle("inf_dt");
  FeatModes("inf_glide");
  FeatToggle("noclip");
  FeatNumber("noclip", 0, "Fly speed", true);

  // ENEMIES (user, #24: stays here; One-hit kills / Infinite enemy HP are also in Enemies > ENEMY HEALTH)
  ui::Group("Enemies");
  FeatToggle("ohk_enemies");
  FeatToggle("enemy_inf_hp");
  {  // an action as a plain row: click = run
    Seen("enemy_kill_all");
    features::Feature* f = features::Find("enemy_kill_all");
    std::string why = ActionWhy("enemy_kill_all");
    RowOpt o;
    o.desc = f ? f->help : "";
    if (!why.empty()) o.desc += "\nNot now: " + why + ".";
    bool sr = features::SpeedrunMode();
    if (sr) o.locked = true, o.lockText = kSpeedrunLock;
    if (ui::Plain("killall", "Kill all enemies", why.empty() ? "" : sr ? kSpeedrunLock : "(" + why + ")", ui::kLocked, o)) {
      if (why.empty())
        features::Trigger("enemy_kill_all");
      else
        Say("Kill all enemies: " + why);
    }
  }

  ui::NextColumn();
  ui::Group("Damage");
  FeatNumber("dmg_dealt", 0);
  FeatNumber("dmg_taken", 0);

  ui::Group("Speed");
  FeatNumber("game_speed", 0);
  FeatNumber("player_speed", 0);
  FeatNumber("enemy_speed", 0);

  // CAMERA (#24: Unlock camera + the former FREECAM group). Freecam (#20): its two modes first, sliders at the
  // bottom. Carrying Dante is on keys (R / F, KEY BINDINGS window).
  ui::Group("Camera");
  FeatToggle("unlock_camera");
  Seen("freecam");
  Seen("freecam_triggers");
  Seen("freecam_carry_hang");  // keys of this group without rows (Hotkeys tab / KEY BINDINGS window)
  Seen("freecam_carry_fall");
  if (features::Feature* f = features::Find("freecam")) {
    features::View v = features::Get("freecam");
    bool trig = v.manualP[2] != 0;
    RowOpt o = FeatOpt(f, v);
    if (ui::Toggle("freecam", f->name, v.on && !trig, o)) camera::ToggleFreecamMode(false);
    RowOpt t = FeatOpt(f, v, false, f->params[2].help);
    if (ui::Toggle("freecam_trig", f->params[2].label, v.on && trig, t)) camera::ToggleFreecamMode(true);
  }
  FeatNumber("freecam", 0, "Speed", true);
  FeatNumber("freecam", 1, "Dante distance", true);
  ui::EndColumns();
}

// ------------------------------------------------------------------ Practice tab
std::string PointLabel(const nav::Mission& m, int i) {
  const nav::Point& p = m.points[i];
  const char* tag = p.kind == nav::Kind::Arena ? "  [before arena]" : p.kind == nav::Kind::Cutscene ? "  [before cutscene]" : "";
  bool kept = !p.cp.empty() && realcp::Find(m.map, p.cp);
  return std::to_string(i + 1) + ". " + p.name + tag + (kept ? "  [created]" : "");
}

std::string ShortMission(const std::string& name) {  // "Mission 12 - Under Siege" -> "M12 – Under Siege"
  std::string s = name;
  auto cut = [&](const char* a, const char* b) {
    if (s.rfind(a, 0) == 0) s = b + s.substr(strlen(a));
  };
  cut("Secret Mission ", "SM");
  cut("Mission ", "M");
  if (size_t d = s.find(" - "); d != std::string::npos) s.replace(d, 3, " \xE2\x80\x93 ");
  return s;
}

std::wstring g_pendingImport;   // run at the start of the next frame (it replaces the mission list)
bool g_pendingDefault = false;  // same, back to the built-in list
std::string g_shareMsg;
bool g_editOpen = false, g_shareOpen = false;

// Edit checkpoints: order, rename, delete the points of the mission you are in (saved to DmCPT_missions.json).
void EditPanel(int mi, nav::Selection& sel) {
  const nav::Mission& m = nav::Missions()[mi];
  ui::Info("Change the order, rename or delete checkpoints of " + ShortMission(m.name) +
           (nav::Edited(mi) ? " (edited)" : "") + ". Saved at once.");
  int pt = nav::PointFor(sel, m.map);
  int n = (int)m.points.size();
  int moveFrom = -1, moveDir = 0, doDelete = -1;
  static char nameBuf[128];
  static int popFor = -1;
  bool openRen = false, openDel = false;
  for (int i = 0; i < n; ++i) {
    bool fixed = i == 0;  // the mission start stays first
    std::vector<Btn> b(4);
    b[0].label = "\xE2\x86\x91";
    b[0].desc = "Move up";
    b[0].kind = fixed || i == 1 ? BtnKind::Disabled : BtnKind::Small;
    b[1].label = "\xE2\x86\x93";
    b[1].desc = "Move down";
    b[1].kind = fixed || i == n - 1 ? BtnKind::Disabled : BtnKind::Small;
    b[2].label = "Rename";
    b[2].desc = "Rename this checkpoint.";
    b[3].label = "Delete";
    b[3].desc = "Remove it from the list (Reset this mission brings it back).";
    b[3].kind = fixed ? BtnKind::Disabled : BtnKind::Small;
    if (fixed) b[3].why = b[0].why = b[1].why = "the mission start stays first";
    RowOpt o;
    o.sub = true;
    o.picked = i == pt;
    o.desc = "Click to pick this checkpoint.";
    int r = ui::ListRow(("ep" + std::to_string(i)).c_str(), PointLabel(m, i), "", ui::kText2, b, o);
    if (r == -2) {
      sel.point = i;
      sel.pointMap = m.map;
      nav::SetSel(sel);
    } else if (r == 0) moveFrom = i, moveDir = -1;
    else if (r == 1) moveFrom = i, moveDir = 1;
    else if (r == 2) {
      snprintf(nameBuf, sizeof nameBuf, "%s", m.points[i].name.c_str());
      popFor = i;
      openRen = true;
    } else if (r == 3) {
      popFor = i;
      openDel = true;
    }
  }
  if (openRen) ImGui::OpenPopup("Rename checkpoint");
  if (openDel) ImGui::OpenPopup("Delete checkpoint");
  if (ImGui::BeginPopup("Rename checkpoint")) {
    if (popFor >= 0 && popFor < n) {
      ImGui::Text("New name for \"%s\":", m.points[popFor].name.c_str());
      if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
      ImGui::SetNextItemWidth(P(260));
      bool enter = ImGui::InputText("##name", nameBuf, sizeof nameBuf, ImGuiInputTextFlags_EnterReturnsTrue);
      if ((ImGui::Button("OK") || enter) && nameBuf[0]) {
        nav::RenamePoint(mi, popFor, nameBuf);
        ImGui::CloseCurrentPopup();
      }
      ImGui::SameLine();
      if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
  }
  if (ImGui::BeginPopup("Delete checkpoint")) {
    if (popFor > 0 && popFor < n) {
      ImGui::Text("Delete \"%s\" from the list?", m.points[popFor].name.c_str());
      if (ImGui::Button("Delete")) {
        doDelete = popFor;
        ImGui::CloseCurrentPopup();
      }
      ImGui::SameLine();
      if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
  }
  if (doDelete > 0 && nav::DeletePoint(mi, doDelete)) {  // after the loop: the list gets shorter
    if (pt == doDelete) pt = 0;
    else if (pt > doDelete) --pt;
    sel.point = pt;
    sel.pointMap = m.map;
    nav::SetSel(sel);
  }
  if (moveFrom >= 0 && nav::MovePoint(mi, moveFrom, moveDir)) {
    if (pt == moveFrom) pt += moveDir;  // the picked point moves with its row
    else if (pt == moveFrom + moveDir) pt -= moveDir;
    sel.point = pt;
    sel.pointMap = m.map;
    nav::SetSel(sel);
  }
  std::vector<Btn> b(2);
  b[0].label = "Rename mission";
  b[0].desc = "Rename this mission in the lists.";
  b[1].label = "Reset this mission";
  b[1].desc = "Back to the built-in name, list and order of this mission (deleted points come back).";
  if (!nav::Edited(mi)) b[1].kind = BtnKind::Disabled, b[1].why = "nothing changed";
  int c = ui::Buttons("editbtns", b);
  if (c == 0) {
    snprintf(nameBuf, sizeof nameBuf, "%s", m.name.c_str());
    ImGui::OpenPopup("Rename mission");
  } else if (c == 1) {
    nav::ResetMission(mi);
    sel.point = 0;
    sel.pointMap = m.map;
    nav::SetSel(sel);
    Say("Mission list reset");
  }
  if (ImGui::BeginPopup("Rename mission")) {
    ImGui::Text("New name for \"%s\":", m.name.c_str());
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(P(260));
    bool enter = ImGui::InputText("##mname", nameBuf, sizeof nameBuf, ImGuiInputTextFlags_EnterReturnsTrue);
    if ((ImGui::Button("OK") || enter) && nameBuf[0]) {
      nav::RenameMission(mi, nameBuf);
      ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
  }
}

// Share checkpoints: export the player's list + created checkpoints as one file, use a friend's file.
void SharePanel() {
  static std::vector<cpsets::SetInfo> sets;
  static bool scanned = false;
  static char name[64] = "My checkpoints";
  static int useAt = -2;  // -1 = the built-in list
  if (!scanned) {
    sets = cpsets::List();
    scanned = true;
  }
  ui::Info("Give your checkpoint list (order, names, created checkpoints) to a friend as one file, or use a file "
           "you got. Files are in the DmCPT_sets folder next to the game.");
  ui::TextField("setname", "List name", name, sizeof name, "My checkpoints", "The name of the file you save.");
  std::vector<Btn> b(3);
  b[0].label = "Save my list to a file";
  b[0].kind = BtnKind::Primary;
  b[0].desc = "Writes <name>.dmcptset into the DmCPT_sets folder.";
  b[1].label = "Open folder";
  b[1].desc = "Shows the DmCPT_sets folder.";
  b[2].label = "Refresh";
  b[2].desc = "Read the folder again.";
  int c = ui::Buttons("sharebtns", b);
  if (c == 0) {
    cpsets::Export(name, &g_shareMsg);
    scanned = false;
  } else if (c == 1) {
    CreateDirectoryW(cpsets::Dir().c_str(), nullptr);
    slots::OpenFolder(cpsets::Dir());
  } else if (c == 2) {
    scanned = false;
  }
  if (!g_shareMsg.empty()) ui::Info(g_shareMsg, g_shareMsg.rfind("Can't", 0) == 0 ? ui::kErr : ui::kOk);
  ui::Info("In use: " + nav::ListName());
  bool isDefault = nav::ListName() == nav::kDefaultList && nav::CatalogSource() == "built in";
  std::vector<Btn> use(1);
  use[0].label = "Use this list";
  use[0].desc = "Your list in use is replaced by this one.";
  if (isDefault) use[0].kind = BtnKind::Disabled, use[0].why = "in use now";
  RowOpt o;
  o.sub = true;
  o.desc = "The checkpoint list that comes with the tool. Always here to go back to.";
  if (ui::ListRow("setdef", std::string(nav::kDefaultList) + " (built into the tool)", "", ui::kText2, use, o) == 0)
    useAt = -1, ImGui::OpenPopup("Use checkpoint list");
  if (sets.empty()) ui::Info("No player lists yet. Put a .dmcptset file you got into the DmCPT_sets folder, then Refresh.");
  for (size_t i = 0; i < sets.size(); ++i) {
    const cpsets::SetInfo& st = sets[i];
    if (!st.ok) {
      ui::Info(st.file + ": can't use this file: " + st.error, ui::kErr);
      continue;
    }
    std::vector<Btn> u(1);
    u[0].label = "Use this list";
    u[0].desc = "Replaces your checkpoint list with this one; its created checkpoints are added to yours.";
    RowOpt so;
    so.sub = true;
    so.desc = st.name + ": " + std::to_string(st.points) + " checkpoints, " + std::to_string(st.kept) + " created" +
              (st.created.empty() ? "" : ", " + st.created);
    if (ui::ListRow(("set" + std::to_string(i)).c_str(), st.name,
                    std::to_string(st.points) + " cp \xC2\xB7 " + std::to_string(st.kept) + " created", ui::kOff, u, so) == 0)
      useAt = (int)i, ImGui::OpenPopup("Use checkpoint list");
  }
  if (ImGui::BeginPopupModal("Use checkpoint list", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
    if (useAt == -1) {
      ImGui::Text("Go back to the default checkpoint list?");
      ImGui::TextDisabled("Your edits to the list in use are lost unless you saved it to a file. Created checkpoints stay.");
    } else if (useAt >= 0 && useAt < (int)sets.size()) {
      ImGui::Text("Use \"%s\"?", sets[useAt].name.c_str());
      ImGui::TextDisabled("Your checkpoint list is replaced by this one (save yours to a file first if you want to "
                          "keep it). Its created checkpoints are added to yours.");
    }
    if (ImGui::Button("Use it")) {
      if (useAt == -1) g_pendingDefault = true;
      else if (useAt >= 0 && useAt < (int)sets.size()) g_pendingImport = sets[useAt].path;
      scanned = false;
      ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
  }
}

void TabPractice() {
  if (!g_pendingImport.empty()) {  // before any reference into the mission list is taken this frame
    cpsets::Import(g_pendingImport, &g_shareMsg);
    g_pendingImport.clear();
  }
  if (g_pendingDefault) {
    nav::UseBuiltin();
    g_shareMsg = std::string("Now using \"") + nav::kDefaultList + "\".";
    g_pendingDefault = false;
  }
  nav::Snapshot s = nav::Now();
  nav::Selection sel = nav::GetSel();
  const auto& ms = nav::Missions();

  // ---- mission select (#24 order: Mission select · Checkpoint · Cutscenes · Dante position · More)
  ui::Group("Mission select");
  if (!ms.empty()) {
    const auto& rooms = nav::DevRooms();
    const int nDev = (int)rooms.size();
    if (sel.selMission < -nDev || sel.selMission >= (int)ms.size()) sel.selMission = 0;
    const bool dev = sel.selMission < 0;
    std::vector<ui::DropItem> mi;
    for (const nav::DevRoom& d : rooms) mi.push_back({d.name});  // the developers' test maps come first
    for (const nav::Mission& m : ms) {
      std::string n = m.name;
      if (size_t d = n.find(" - "); d != std::string::npos) n.replace(d, 3, " – ");
      mi.push_back({n});
    }
    RowOpt o;
    o.desc = "Pick any mission or secret mission. Works in a mission and in the main menu.\n"
             "Dev room: the developers' test arena. Flat open ground, no story, no cutscenes. Spawn any enemy from "
             "the Enemies tab and practice; Cheats, positions and Visuals work there too. Dante keeps the abilities "
             "of your save. Not on game v1.0: that version crashes there.";
    int r = ui::Drop("msmission", "Mission", mi, dev ? -sel.selMission - 1 : nDev + sel.selMission, o);
    if (r >= 0) {
      sel.selMission = r < nDev ? -(r + 1) : r - nDev;
      sel.selPoint = 0;
      nav::SetSel(sel);
    }
  }
  if (!ms.empty() && sel.selMission < 0) {
    // ---- a dev room: one start point, any difficulty
    std::vector<ui::DropItem> di;
    for (int d = 0; d < nav::kDifficulties; ++d) di.push_back({nav::DifficultyName(d)});
    RowOpt od;
    od.desc = "Difficulty in the Dev room: enemies you spawn there are as tough as on this difficulty.";
    int r = ui::Drop("msdiff", "Difficulty", di, sel.selDifficulty, od);
    if (r >= 0) {
      sel.selDifficulty = r;
      nav::SetSel(sel);
    }
    RowOpt op;
    op.desc = "The Dev room has one start point.";
    ui::Drop("mspoint", "Checkpoint", {{"Start of the map"}}, 0, op);
    std::vector<Btn> b = {ActionBtn("nav_mission", "Start mission", BtnKind::Primary, {},
                                    "Loads the Dev room on the picked difficulty. Your save keeps its abilities and "
                                    "progress; like any mission start, Continue then starts in the Dev room.")};
    if (ui::Buttons("msgo", b) == 0) RunAction("nav_mission", b[0]);
  } else if (!ms.empty()) {
    const nav::Mission& m = ms[sel.selMission];
    std::vector<ui::DropItem> di;
    for (int d = 0; d < nav::kDifficulties; ++d) di.push_back({nav::DifficultyName(d)});
    RowOpt od;
    od.desc = "Difficulty for Start mission: any of the 7, also ones you have not unlocked. Nothing is unlocked in "
              "your save.";
    if (m.secret) od.locked = true, od.lockText = "[set by the secret mission]";
    int r = ui::Drop("msdiff", "Difficulty", di, sel.selDifficulty, od);
    if (r >= 0) {
      sel.selDifficulty = r;
      nav::SetSel(sel);
    }
    std::vector<ui::DropItem> pi;
    std::vector<int> idx;
    for (int i = 0; i < (int)m.points.size(); ++i)
      if (m.points[i].Loadable()) pi.push_back({PointLabel(m, i)}), idx.push_back(i);
    int cur = 0;
    for (size_t i = 0; i < idx.size(); ++i)
      if (idx[i] == sel.selPoint) cur = (int)i;
    RowOpt op;
    op.desc = "Where in the mission to start.";
    r = ui::Drop("mspoint", "Checkpoint", pi, cur, op);
    if (r >= 0 && r < (int)idx.size()) {
      sel.selPoint = idx[r];
      nav::SetSel(sel);
    }
    std::vector<Btn> b = {ActionBtn("nav_mission", "Start mission", BtnKind::Primary)};
    if (ui::Buttons("msgo", b) == 0) RunAction("nav_mission", b[0]);
  }

  // ---- checkpoints of the current mission
  ui::Group("Checkpoint");
  const nav::Mission* cur = s.missionIndex >= 0 ? &ms[s.missionIndex] : nullptr;
  if (cur) {
    // a checkpoint just created that is not in the list goes in after the picked one (and gets picked)
    realcp::Created made;
    auto addPoint = [&](const std::string& cpName, const realcp::Created* at) {
      nav::Point np;
      np.id = np.cp = cpName;
      np.name = nav::NiceName(cpName);
      np.kind = nav::Kind::Checkpoint;
      if (at && at->hasPos) {
        np.hasPos = true;
        np.pos = {at->x, at->y, at->z};
        np.yaw = at->yaw;
      }
      int idx = nav::AddPoint(s.missionIndex, np, nav::PointFor(sel, cur->map));
      if (idx >= 0) {
        sel.point = idx;
        sel.pointMap = cur->map;
        nav::SetSel(sel);
      }
    };
    if (realcp::TakeCreated(made) && _stricmp(made.map.c_str(), cur->map.c_str()) == 0 &&
        nav::FindPoint(s.missionIndex, made.name) < 0)
      addPoint(made.name, &made);
    int pt = nav::PointFor(sel, cur->map);
    if (pt >= (int)cur->points.size()) pt = 0;
    std::vector<ui::DropItem> items;
    for (int i = 0; i < (int)cur->points.size(); ++i) items.push_back({PointLabel(*cur, i)});
    RowOpt o;
    o.desc = "Checkpoints of the mission you are in. [created] = one you made with Create: it loads exactly where "
             "you made it.";
    int r = ui::Drop("curpoint", "Checkpoint", items, pt, o);
    if (r >= 0) {
      pt = r;
      sel.point = pt;
      sel.pointMap = cur->map;
      nav::SetSel(sel);
    }
    const nav::Point& p = cur->points[pt];
    std::vector<Btn> b = {
        ActionBtn("nav_checkpoint", "Load", BtnKind::Primary, p.Loadable() ? "" : "this point is for Teleport only"),
        ActionBtn("nav_teleport", "Teleport", BtnKind::Normal, p.hasPos ? "" : "no position known for this point"),
        ActionBtn("nav_keep", "Create"), ActionBtn("nav_restart", "Restart mission")};
    const char* ids[] = {"nav_checkpoint", "nav_teleport", "nav_keep", "nav_restart"};
    int c = ui::Buttons("cpbtns", b);
    if (c >= 0) RunAction(ids[c], b[c]);
    realcp::Entry ke;
    Seen("nav_delete_mine");  // its place, also while the picked point is not one of yours (no button then)
    if (!p.cp.empty() && realcp::Find(cur->map, p.cp, &ke)) {
      ui::Info("Your checkpoint: loads exactly where you made it (like Continue).", ui::kOk);
      std::vector<Btn> d(1);
      d[0].label = "Delete my checkpoint";
      d[0].desc = std::string("Deletes the checkpoint you made (") + nav::DifficultyName(ke.difficulty) + ", " +
                  ke.saved + "). This point then loads the normal way again.";
      if (ui::Buttons("delmine", d) == 0) {
        realcp::Forget(cur->map, p.cp);
        Say("Your checkpoint deleted: this point loads the normal way again");
      }
    }
    // created earlier but not in the list (deleted from it, or from a friend's set)
    for (const realcp::Entry& e : realcp::List()) {
      if (_stricmp(e.map.c_str(), cur->map.c_str()) != 0 || nav::FindPoint(s.missionIndex, e.name) >= 0) continue;
      std::vector<Btn> ab(2);
      ab[0].label = "Add";
      ab[0].desc = "Put it into the list after the picked checkpoint.";
      ab[1].label = "Delete";
      ab[1].desc = "Delete this created checkpoint.";
      RowOpt ro;
      ro.sub = true;
      ro.desc = "A checkpoint you created that is not in the list.";
      int rr = ui::ListRow(("nl" + e.name).c_str(), "Your created checkpoint \"" + nav::NiceName(e.name) + "\" is not in the list",
                           "", ui::kText2, ab, ro);
      if (rr == 0) addPoint(e.name, nullptr);
      if (rr == 1) realcp::Forget(e.map, e.name);
    }
  } else {
    RowOpt o;
    o.desc = "Checkpoints of the mission you are in.";
    ui::Plain("curpoint", "Checkpoint",
              s.devRoom >= 0 ? "(no checkpoints in the Dev room)" : s.frontEnd ? "(in a mission only)" : "(loading)",
              ui::kLocked, o);
    std::vector<Btn> b = {ActionBtn("nav_checkpoint", "Load", BtnKind::Primary), ActionBtn("nav_teleport", "Teleport"),
                          ActionBtn("nav_keep", "Create"), ActionBtn("nav_restart", "Restart mission")};
    const char* ids[] = {"nav_checkpoint", "nav_teleport", "nav_keep", "nav_restart"};
    int c = ui::Buttons("cpbtns", b);
    if (c >= 0) RunAction(ids[c], b[c]);
    Seen("nav_delete_mine");  // its place (the button shows in a mission, on a point of yours)
  }

  // ---- cutscenes
  ui::Group("Cutscenes");
  FeatToggle("skip_cutscenes");
  FeatToggle("skip_popups");

  // ---- Dante's positions
  ui::Group("Dante position");
  {
    ui::Slots sl;
    sl.label = "Slot";
    sl.first = 1;
    sl.count = nav::kPosSlots;
    sl.picked = sel.slot;
    for (int i = 0; i < nav::kPosSlots; ++i)
      if (s.slot[i]) sl.saved |= 1u << i;
    sl.desc = "Slots 1-3 are Dante's. Enemy positions 4-6 are in the Enemies tab.";
    std::vector<Btn> b = {ActionBtn("nav_save_pos", "Save"), ActionBtn("nav_load_pos", "Load")};
    if (!s.slot[sel.slot] && b[1].kind != BtnKind::Disabled)
      b[1].kind = BtnKind::Disabled, b[1].why = "slot " + std::to_string(sel.slot + 1) + " is empty";
    int slot = -1;
    int c = ui::Buttons("pos", b, &sl, &slot);
    if (slot >= 0) {
      sel.slot = slot;
      nav::SetSel(sel);
    }
    if (c == 0) RunAction("nav_save_pos", b[0]);
    if (c == 1) RunAction("nav_load_pos", b[1]);
    ui::Info("Positions are kept until you leave the map.");
  }

  // ---- more
  ui::Group("More");
  {
    if (g_forceDetails) g_editOpen = g_shareOpen = true;
    std::vector<Btn> b(2);
    b[0].label = "Edit checkpoints";
    b[0].kind = g_editOpen ? BtnKind::Primary : BtnKind::Normal;
    b[0].desc = "Change the order, rename or delete checkpoints of this mission.";
    if (!cur) b[0].kind = BtnKind::Disabled, b[0].why = kNotInMission;
    b[1].label = "Share checkpoints";
    b[1].kind = g_shareOpen ? BtnKind::Primary : BtnKind::Normal;
    b[1].desc = "Save your checkpoint list to a file or use a friend's list.";
    int c = ui::Buttons("more", b);
    if (c == 0) {
      if (b[0].kind == BtnKind::Disabled) Say("Edit checkpoints: in a mission only");
      else g_editOpen = !g_editOpen;
    }
    if (c == 1) g_shareOpen = !g_shareOpen;
    if (g_editOpen && cur) {
      ui::Group("Edit checkpoints");
      EditPanel(s.missionIndex, sel);
    }
    if (g_shareOpen) {
      ui::Group("Share checkpoints");
      SharePanel();
    }
  }
}

// ------------------------------------------------------------------ Enemies tab
void TabEnemies() {
  enemies::Snapshot es = enemies::Now();
  enemies::Selection sel = enemies::GetSel();
  nav::Snapshot ns = nav::Now();
  bool changed = false;

  ui::Group("Spawn");
  {
    std::vector<ui::DropItem> items;
    int cur = 0;
    for (size_t i = 0; i < es.kinds.size(); ++i) {
      enemies::Avail a = i < es.avail.size() ? es.avail[i] : enemies::Avail::Unknown;
      const char* t = enemies::AvailText(a);
      items.push_back({es.kinds[i].name + (*t ? std::string("  (") + t + ")" : ""), a == enemies::Avail::Missing ? ui::kLocked : 0u});
      if (es.kinds[i].id == sel.kind) cur = (int)i;
    }
    RowOpt o;
    o.desc = "Every regular enemy of the game, by its in-game name (bosses live in their own levels). \"loads first\" "
             "= it takes a second or two before it appears.";
    int r = ui::Drop("enemy", "Enemy", items, cur, o);
    if (r >= 0 && r < (int)es.kinds.size()) sel.kind = es.kinds[r].id, changed = true;
  }
  {
    float v = (float)sel.count;
    ui::NumSpec n;
    n.min = 1, n.max = 10, n.step = 1, n.def = 1, n.hardMax = (float)enemies::kMaxCount, n.integer = true;
    RowOpt o;
    o.desc = "How many enemies to spawn (type up to " + std::to_string(enemies::kMaxCount) + ").";
    if (ui::Number("count", "How many", &v, n, sel.count != 1, o)) sel.count = (int)v, changed = true;
  }
  {
    std::vector<ui::DropItem> w = {{"In front of Dante"}, {"Position 4"}, {"Position 5"}, {"Position 6"}};
    int cur = sel.where == 0 ? 0 : sel.posSlot - nav::kPosSlots + 1;
    RowOpt o;
    o.desc = "In front of Dante, or at one of your enemy positions 4-6.";
    int r = ui::Drop("where", "Where", w, cur, o);
    if (r == 0) sel.where = 0, changed = true;
    if (r > 0) sel.where = 1, sel.posSlot = nav::kPosSlots + r - 1, changed = true;
  }
  if (sel.where == 0) {
    float v = sel.distance;
    ui::NumSpec n;
    n.min = 1, n.max = 20, n.step = 1, n.def = 4, n.hardMax = 100, n.unit = " m";
    RowOpt o;
    o.desc = "How far in front of Dante they appear (where the camera looks).";
    if (ui::Number("dist", "Distance", &v, n, std::fabs(v - 4) > 1e-3f, o)) sel.distance = v, changed = true;
  }
  int epos = sel.where == 1 ? sel.posSlot : nav::kPosSlots;  // the enemy position "Save here" writes
  {
    ui::Slots sl;
    sl.label = "Positions";
    sl.first = nav::kPosSlots + 1;
    sl.count = nav::kAllPosSlots - nav::kPosSlots;
    sl.picked = sel.where == 1 ? sel.posSlot - nav::kPosSlots : -1;
    for (int i = 0; i < sl.count; ++i)
      if (ns.slot[nav::kPosSlots + i]) sl.saved |= 1u << i;
    sl.desc = "Enemy positions 4-6: spawn there. They are separate from Dante's slots 1-3 and kept until you leave "
              "the map.";
    int slot = -1;
    ui::Buttons("epos", {}, &sl, &slot);
    if (slot >= 0) sel.where = 1, sel.posSlot = nav::kPosSlots + slot, epos = sel.posSlot, changed = true;
  }
  {
    std::vector<Btn> b = {ActionBtn("enemy_save_pos", ("Save here as " + std::to_string(epos + 1)).c_str())};
    if (ui::Buttons("esave", b) == 0) {
      if (b[0].kind == BtnKind::Disabled) RunAction("enemy_save_pos", b[0]);
      else features::Trigger("enemy_save_pos");
    }
  }
  if (changed) {
    enemies::SetSel(sel);
    MarkConfigDirty();
  }
  {
    std::vector<Btn> b = {ActionBtn("enemy_spawn", "Spawn", BtnKind::Primary), ActionBtn("enemy_kill_all", "Kill all enemies"),
                          ActionBtn("enemy_despawn", "Despawn spawned")};
    const char* ids[] = {"enemy_spawn", "enemy_kill_all", "enemy_despawn"};
    int c = ui::Buttons("spawn", b);
    if (c == 0 && b[0].kind != BtnKind::Disabled && sel.where == 1 && !ns.slot[sel.posSlot])
      Say("Position " + std::to_string(sel.posSlot + 1) + " is empty: save it first");
    else if (c >= 0)
      RunAction(ids[c], b[c]);
  }
  if (es.mission)
    ui::Info("Enemies alive: " + std::to_string(es.active) + "  (spawned by you: " + std::to_string(es.spawned) + ")");

  ui::Group("Enemy health");
  FeatToggle("enemy_show_hp");
  FeatToggle("ohk_enemies");   // #24: the same rows as in Cheats > ENEMIES (one feature, two places)
  FeatToggle("enemy_inf_hp");

  ui::Group("Damage log");
  FeatToggle("damage_log");
  {
    RowOpt o;
    o.desc = "The log is visible only while this menu is open, but it keeps counting hits.";
    if (ui::Toggle("hidelog", "Hide log in-game", damagelog::HideInGame(), o))
      damagelog::SetHideInGame(!damagelog::HideInGame());
    std::vector<ui::DropItem> f = {{"All hits"}, {"Dante's hits"}, {"Hits on Dante"}};
    o.desc = "Which hits the log lists.";
    int r = ui::Drop("logfilter", "Show", f, damagelog::Filter(), o);
    if (r >= 0) damagelog::SetFilter(r), MarkConfigDirty();
    std::vector<ui::DropItem> v = {{"Hits"}, {"Moves"}};
    o.desc = "Hits: every hit. Moves: totals per move.";
    r = ui::Drop("logview", "View", v, damagelog::View(), o);
    if (r >= 0) damagelog::SetView(r);
    std::vector<ui::DropItem> w = {{"Add to the hit"}, {"Separate line"}};
    o.desc = "Some bosses take extra damage on a weak spot. Add to the hit: it is added to the hit that caused it "
             "(shown in red). Separate line: a line of its own.";
    r = ui::Drop("logweak", "Weak spot", w, damagelog::MergeWeak() ? 0 : 1, o);
    if (r >= 0) damagelog::SetMergeWeak(r == 0), MarkConfigDirty();
    Seen("damage_log_clear");
    std::vector<Btn> b(2);
    b[0].label = "Clear log";
    b[0].desc = "Empties the log.";
    b[1].label = "Export CSV";
    b[1].desc = "Saves the hits shown (and the totals per move) as a table file in DmCPT_logs next to the game.";
    int c = ui::Buttons("logbtns", b);
    if (c == 0) {
      damagelog::Clear();
      Say("Log cleared");
    } else if (c == 1) {
      std::string path;
      bool ok = damagelog::ExportCsv(&path);
      size_t s = path.find("DmCPT_logs");
      Say(ok ? "Saved " + (s != std::string::npos ? path.substr(s) : path) : "Could not save the file");
    }
  }
}

// ------------------------------------------------------------------ Visuals tab
// INPUT DISPLAY (#23): the switch, then its settings (nested), then Clear · Reset position. Only shows, not a cheat.
void InputDisplayGroup() {
  ui::Group("Input display");
  FeatToggle("input_display");
  inputdisp::Options o = inputdisp::GetOptions();
  bool ch = false;
  RowOpt ro;
  ro.sub = true;
  ro.desc = "Gamepad: Xbox buttons. Keyboard: the keys set in the game's own controls menu. Text: short names. "
            "Each action has its own colour.";
  int r = ui::Drop("idstyle", "Style", {{"Gamepad"}, {"Keyboard"}, {"Text"}}, o.style, ro);
  if (r >= 0 && r != o.style) o.style = r, ch = true;
  ro.desc = "60 fps frames: 1 frame = 1/60 s of game time, like fighting games (at Game speed 0.5x a hold counts half). "
            "Real frames: the frames the game really drew.";
  r = ui::Drop("idframes", "Frames", {{"60 fps frames"}, {"Real frames"}}, o.frames, ro);
  if (r >= 0 && r != o.frames) o.frames = r, ch = true;
  ui::NumSpec n;
  n.min = 5, n.max = 30, n.step = 1, n.def = 15, n.hardMax = 30, n.integer = true;
  float rows = (float)o.rows;
  ro.desc = "How many inputs the list shows.";
  if (ui::Number("idrows", "Rows", &rows, n, o.rows != 15, ro)) o.rows = (int)std::lround(rows), ch = true;
  ro.desc = "Also shows the moments when nothing is held, with how long they lasted.";
  if (ui::Toggle("idneutral", "Show neutral", o.neutral, ro)) o.neutral = !o.neutral, ch = true;
  n = {};
  n.min = 0.5f, n.max = 2.0f, n.step = 0.1f, n.def = 1.3f, n.hardMax = 2.0f, n.unit = "\xC3\x97";
  ro.desc = "Size of the list.";
  ch |= ui::Number("idsize", "Size", &o.size, n, std::fabs(o.size - 1.3f) > 1e-3f, ro);
  float bg = std::round(o.bg * 100.0f);
  n = {};
  n.min = 0, n.max = 100, n.step = 10, n.def = 40, n.hardMax = 100, n.integer = true, n.unit = "%";
  ro.desc = "A dark box behind the list: 0% = none, 100% = black.";
  if (ui::Number("idbg", "Background", &bg, n, std::fabs(bg - 40) > 0.5f, ro)) o.bg = bg / 100.0f, ch = true;
  n = {};
  n.min = 0, n.max = 10, n.step = 1, n.def = 0, n.hardMax = 60, n.unit = " s";
  ro.desc = "Fades the list out after this many seconds without input. 0 = never.";
  ch |= ui::Number("idhide", "Hide after", &o.hideAfter, n, o.hideAfter > 0, ro);
  if (ch) inputdisp::SetOptions(o);
  std::vector<Btn> b = {ActionBtn("input_display_clear", "Clear"),
                        ActionBtn("input_display_reset_position", "Reset position")};
  int c = ui::Buttons("idbtn", b);
  if (c == 0) inputdisp::Clear();  // at once (render thread anyway)
  else if (c == 1) inputdisp::ResetPosition();
}

// A collision row with its Movement capsule option behind a triangle (#38). Closed at first, open when the capsule is
// already on; the triangle has the accent colour while it is on.
void CollisionRows(const char* id, int* open) {
  Seen(id);
  features::Feature* f = features::Find(id);
  if (!f || f->params.empty()) return;
  features::View v = features::Get(id);
  bool capsule = v.manualP[0] != 0;
  if (*open < 0) *open = capsule;
  bool show = *open != 0;
  RowOpt o = FeatOpt(f, v);
  o.more = &show;
  o.moreOn = capsule;
  o.moreDesc = show ? "Hides the Movement capsule line." : "Shows one more line: Movement capsule.";
  if (ui::Toggle(id, f->name, v.on, o)) features::ToggleManual(id);
  if (show) FeatOption(id, 0);
  *open = show;
}

// Two columns (#38): shapes of bodies and attacks + the timing trainers | the level + Input display + settings.
void TabVisuals() {
  ui::BeginColumns("##visuals");
  ui::Group("Collisions");
  static int enemyMore = -1, playerMore = -1;
  CollisionRows("vis_enemy_collision", &enemyMore);
  CollisionRows("vis_player_collision", &playerMore);
  ui::Group("Attacks");
  FeatToggle("vis_hitboxes");
  FeatNumber("vis_hitboxes", 0, "Keep on screen", true);
  FeatToggle("vis_area_damage");
  FeatNumber("vis_area_damage", 0, "Keep on screen", true);
  FeatToggle("vis_hit_markers");
  FeatToggle("vis_level_hazards");
  ui::Group("Timing");
  TrickTimingRows();
  EvadeTimingRows();

  ui::NextColumn();
  ui::Group("Triggers");
  FeatToggle("vis_cutscene_triggers");
  FeatToggle("vis_arena_triggers");
  FeatToggle("vis_loading_zones");
  FeatToggle("vis_other_triggers");
  {  // one grid option for every kind of trigger (like the walls' Grid)
    visuals::Options o = visuals::GetOptions();
    RowOpt g;
    g.sub = true;
    g.desc = "A 1 m grid on the triggers near Dante (all kinds), so their size and height are easy to read.";
    if (ui::Toggle("vtrig_grid", "Grid (1 m)", o.triggerGrid, g)) {
      o.triggerGrid = !o.triggerGrid;
      visuals::SetOptions(o);
      MarkConfigDirty();
    }
  }
  if (features::Get("vis_cutscene_triggers").applied || features::Get("vis_arena_triggers").applied ||
      features::Get("vis_loading_zones").applied || features::Get("vis_other_triggers").applied) {
    visuals::Stats st = visuals::GetStats();
    ui::Info("In this part of the level: " + std::to_string(st.triggers[0]) + " cutscene, " +
             std::to_string(st.triggers[1]) + " arena, " + std::to_string(st.triggers[3]) + " loading, " +
             std::to_string(st.triggers[2]) + " other");
  }
  ui::Group("Walls");
  FeatToggle("vis_invisible_walls");
  FeatOption("vis_invisible_walls", 0);

  InputDisplayGroup();  // #24: above Options / Colours (those two are about the shapes above)

  ui::Group("Options");
  visuals::Options o = visuals::GetOptions();
  bool ch = false;
  RowOpt ro;
  ro.desc = "Names next to the shapes: what a trigger starts (Arena, Cutscene, what a loading zone loads) and the name of an attack.";
  if (ui::Toggle("vlabels", "Show labels", o.labels, ro)) o.labels = !o.labels, ch = true;
  ro.desc = "Triggers and invisible walls behind the level's walls and floors are not drawn. Off: they show "
            "through everything.";
  bool na = o.occlude && !visuals::OcclusionLive() && features::Status().mission;
  if (na) ro.desc += "\nNot available right now: the game's depth picture was not found this frame.";
  if (ui::Toggle("vocc", na ? "Hide behind walls (not available now)" : "Hide behind walls", o.occlude, ro))
    o.occlude = !o.occlude, ch = true;
  ui::NumSpec md;
  md.min = 5, md.max = 200, md.step = 5, md.def = 40, md.hardMax = 2000, md.unit = " m", md.integer = true;
  ro.desc = "Shapes farther than this are not drawn (triggers are always drawn).";
  ch |= ui::Number("vdist", "Max distance", &o.maxDistance, md, std::fabs(o.maxDistance - 40) > 1e-3f, ro);
  ui::NumSpec lw;
  lw.min = 1, lw.max = 5, lw.step = 0.5f, lw.def = 1.5f, lw.hardMax = 20;
  ro.desc = "Line thickness of all shapes.";
  ch |= ui::Number("vwidth", "Line width", &o.thickness, lw, std::fabs(o.thickness - 1.5f) > 1e-3f, ro);
  if (ch) {
    visuals::SetOptions(o);
    MarkConfigDirty();
  }

  ui::Group("Colours");
  using visuals::Cat;
  ui::Legend({{visuals::Color(Cat::Enemy), "Enemy body"},
              {visuals::Color(Cat::Player), "Dante body"},
              {visuals::Color(Cat::Hitbox), "Dante attacks"},
              {visuals::EnemyHitboxColor(), "Enemy attacks"},
              {visuals::Color(Cat::Area), "Explosions, zones"},
              {visuals::Color(Cat::Hazard), "Level hazards"},
              {visuals::Color(Cat::HitMarker), "Dante hits"},
              {visuals::HitOnDanteColor(), "Hits on Dante"},
              {visuals::Color(Cat::Arena), "Arena"},
              {visuals::Color(Cat::Cutscene), "Cutscene"},
              {visuals::Color(Cat::Loading), "Loading zones"},
              {visuals::Color(Cat::OtherTrigger), "Other triggers"},
              {visuals::Color(Cat::Walls), "Invisible walls"}});
  ui::EndColumns();
}

// ------------------------------------------------------------------ KEY BINDINGS window (#21)
// Every feature that can have a key, by tab and group, in the order of the rows of the tabs. The KEY BINDINGS
// window is drawn from this list only. A new feature with a key: put it here at the place of its row (a bindable
// feature missing here is still shown, under OTHER at the end, and logged). Autorun "bindlayout" checks this list
// against what the tabs really draw (Seen() in the row helpers). Ids without a key (noBind) keep their place but
// are not shown.
struct BindGroup {
  const char* name;
  std::vector<const char*> ids;
};
struct BindSection {
  const char* tab;
  std::vector<BindGroup> groups;
};
const std::vector<BindSection>& BindLayout() {
  static const std::vector<BindSection> k = {
      {"Cheats",
       {{"Player", {"inf_hp", "ohko_player", "inf_dt", "inf_glide", "noclip"}},
        {"Enemies", {"ohk_enemies", "enemy_inf_hp", "enemy_kill_all"}},
        {"Damage", {"dmg_dealt", "dmg_taken"}},
        {"Speed", {"game_speed", "player_speed", "enemy_speed"}},
        {"Camera",
         {"unlock_camera", "freecam", "freecam_triggers", "freecam_carry_hang", "freecam_carry_fall"}}}},
      {"Practice",
       {{"Mission select", {"nav_mission"}},
        {"Checkpoint", {"nav_checkpoint", "nav_teleport", "nav_keep", "nav_restart", "nav_delete_mine"}},
        {"Cutscenes", {"skip_cutscenes", "skip_popups"}},
        {"Dante position", {"nav_save_pos", "nav_load_pos"}}}},
      {"Enemies",
       {{"Spawn", {"enemy_save_pos", "enemy_spawn", "enemy_kill_all", "enemy_despawn"}},
        {"Enemy health", {"enemy_show_hp", "ohk_enemies", "enemy_inf_hp"}},
        {"Damage log", {"damage_log", "damage_log_clear"}}}},
      {"Visuals",
       {{"Collisions", {"vis_enemy_collision", "vis_player_collision"}},
        {"Attacks", {"vis_hitboxes", "vis_area_damage", "vis_hit_markers", "vis_level_hazards"}},
        {"Timing",
         {"trick_timing", "trick_timing_clear", "trick_timing_reset_position", "evade_timing", "evade_timing_clear",
          "evade_timing_reset_position"}},
        {"Triggers", {"vis_cutscene_triggers", "vis_arena_triggers", "vis_loading_zones", "vis_other_triggers"}},
        {"Walls", {"vis_invisible_walls"}},
        {"Input display", {"input_display", "input_display_clear", "input_display_reset_position"}}}},
      {"Save states",  // #29: per slot, load (F5..) then save (Alt+F5.., #30)
       {{"Slots", {"ss_load_1", "ss_save_1", "ss_load_2", "ss_save_2", "ss_load_3", "ss_save_3", "ss_load_4",
                   "ss_save_4", "ss_load_5", "ss_save_5"}}}},
      {"Runs",
       {{"Speedrun", {"speedrun_mode", "speedrun_start", "speedrun_reset", "timer_reset"}},
        {"Timers", {"timer_run_ls", "timer_mission_ls", "timer_mission_igt", "timer_run_rta", "timer_total_igt"}},
        {"Look", {"timer_reset_position"}}}},
  };
  return k;
}

int FeatureIndex(const std::string& id) {
  const auto& all = features::All();
  for (size_t i = 0; i < all.size(); ++i)
    if (id == all[i]->id) return (int)i;
  return -1;
}

bool Bindable(const char* id) {
  features::Feature* f = features::Find(id);
  return f && !f->noBind;
}

// The window's sections: the layout without ids that have no key, + OTHER for bindable features left out of it.
// A feature drawn in two tabs (One-hit kills, Infinite enemy HP, Kill all enemies) gets one key row: at its
// first place in the layout (#24).
std::vector<BindSection> BindSections() {
  std::vector<BindSection> out;
  std::set<std::string> listed;
  for (const BindSection& s : BindLayout()) {
    BindSection o{s.tab, {}};
    for (const BindGroup& g : s.groups) {
      BindGroup og{g.name, {}};
      for (const char* id : g.ids) {
        if (!listed.insert(id).second) continue;  // shown earlier already
        if (Bindable(id)) og.ids.push_back(id);
      }
      if (!og.ids.empty()) o.groups.push_back(og);
    }
    if (!o.groups.empty()) out.push_back(o);
  }
  BindGroup other{"Other", {}};
  for (features::Feature* f : features::All())
    if (!f->noBind && !listed.count(f->id)) other.ids.push_back(f->id);
  if (!other.ids.empty()) {
    static bool logged = false;
    if (!logged) {
      logged = true;
      for (const char* id : other.ids) LOG("bindwin: '%s' is not in the key bindings layout (shown under OTHER)", id);
    }
    out.push_back({"Other", {other}});
  }
  return out;
}

// Height of a section in css px (the same sizes ui::Section / Group / KeyCell use).
float SectionCss(const BindSection& s) {
  float h = 7 + ui::kSectionCss * 1.15f + 6 + 8;
  for (const BindGroup& g : s.groups) h += 7 + 11 * 1.25f + 2 + 22.0f * g.ids.size();
  return h;
}

// Sections in order into k columns (a section never splits): the split with the lowest tallest column.
std::vector<int> SplitColumns(const std::vector<float>& h, int k) {
  int n = (int)h.size();
  std::vector<int> best, cur;  // cur[c] = first section of column c + 1
  float bestMax = 1e30f;
  std::function<void(int, int, float)> go = [&](int start, int col, float mx) {
    if (col == k - 1) {
      float t = 0;
      for (int i = start; i < n; ++i) t += h[i];
      mx = std::max(mx, t);
      if (mx < bestMax - 0.01f) bestMax = mx, best = cur;
      return;
    }
    float t = 0;
    for (int e = start + 1; e <= n - (k - 1 - col); ++e) {
      t += h[e - 1];
      cur.push_back(e);
      go(e, col + 1, std::max(mx, t));
      cur.pop_back();
    }
  };
  go(0, 0, 0);
  std::vector<int> colOf(n, 0);
  int c = 0;
  for (int i = 0; i < n; ++i) {
    while (c < (int)best.size() && i >= best[c]) ++c;
    colOf[i] = c;
  }
  return colOf;
}

// Names of everything else that uses a key overlapping *b (features, presets, the menu key).
std::string UsedAlsoBy(const hotkeys::Bind* b) {
  std::vector<std::string> names;
  const auto& all = features::All();
  features::Data& d = features::D();
  for (size_t i = 0; i < d.binds.size() && i < all.size(); ++i)
    if (&d.binds[i] != b && !all[i]->noBind && !d.binds[i].Empty() && hotkeys::Overlaps(*b, d.binds[i]))
      names.push_back(all[i]->name);
  for (const auto& p : d.presets)
    if (&p.bind != b && !p.bind.Empty() && hotkeys::Overlaps(*b, p.bind)) names.push_back("preset " + p.name);
  if (&g_cfg.menuKey != b && !g_cfg.menuKey.Empty() && hotkeys::Overlaps(*b, g_cfg.menuKey))
    names.push_back("Open / close menu");
  std::string s;
  for (const auto& n : names) s += (s.empty() ? "" : ", ") + n;
  return s;
}

constexpr float kBindsColCss = 330;             // a column is at least this wide (css px)
constexpr float kBindsW = 1140, kBindsH = 660;  // first opening: 1080p -> about 1824 x 1037 px, centred
constexpr int kBindsHintLines = 3;              // the hint box: 3 lines (the menu: 4), more rows fit
constexpr ImU32 kBindsBg = IM_COL32(8, 8, 10, 247);  // nearly opaque: the menu under it must not show through
std::atomic<float> g_bindsSet[4] = {-1, -1, -1, -1};  // autorun bindwin_set: x y w h as fractions of the screen
std::string g_bindsHint;                          // the window's own hint (the menu keeps its own)
std::atomic<int> g_bindsCols{0};                  // columns of the last frame (autorun log)

bool CaptureIsFeature() {
  const hotkeys::Bind* t = hotkeys::CaptureTarget();
  if (!t) return false;
  auto lk = features::Lock();
  for (const auto& b : features::D().binds)
    if (&b == t) return true;
  return false;
}
void CancelWindowCapture() {
  if (CaptureIsFeature()) hotkeys::CancelCapture();
}

void BindsHeader(const ImVec2& wp, float W) {
  ImDrawList* dl = ImGui::GetWindowDrawList();
  float h = P(24), tpx = P(13);
  ui::Text(dl, ui::F::Title, tpx, ImVec2(wp.x + P(10), wp.y + (h - tpx) * 0.5f), ui::kText, "KEY BINDINGS", tpx * 0.14f);
  ImVec2 x0(wp.x + W - P(4) - P(22), wp.y + P(1));
  ImGui::SetCursorScreenPos(x0);
  bool close = ImGui::InvisibleButton("##bclose", ImVec2(P(22), P(22)));
  bool xh = ImGui::IsItemHovered();
  if (xh) dl->AddRectFilled(x0, ImVec2(x0.x + P(22), x0.y + P(22)), ui::Accent());
  float xpx = P(14);
  ImVec2 xs = ui::Measure(ui::F::Mono, xpx, "\xC3\x97");
  ui::Text(dl, ui::F::Mono, xpx, ImVec2(x0.x + (P(22) - xs.x) * 0.5f, x0.y + (P(22) - xpx) * 0.5f),
           xh ? ui::kWhite : IM_COL32(0x9A, 0x9A, 0x9A, 255), "\xC3\x97");
  if (xh) ui::SetHint("Closes this window (Hotkeys tab: Open key bindings window opens it again).");
  if (close) {
    g_cfg.bindsOpen = false;
    CancelWindowCapture();
    MarkConfigDirty();
    LOG("menu: key bindings window closed (x)");
  }
  float ly = wp.y + h;
  dl->AddRectFilled(ImVec2(wp.x, ly), ImVec2(wp.x + W, ly + std::max(1.0f, std::round(P(2)))), ui::Accent());
  ImGui::SetCursorScreenPos(ImVec2(wp.x, ly + std::max(1.0f, std::round(P(2)))));
}

float HintHeight(const std::string& text, float W, std::vector<std::string>* lines, int maxLines = 4);

void BindsWindow() {
  ImGuiIO& io = ImGui::GetIO();
  ImVec2 ds = io.DisplaySize;
  if (ds.x <= 0 || ds.y <= 0) return;
  float ss = ui::Screen() * ui::kBoost;
  static bool placed = false;
  static float placedW = -1;
  static ImVec2 placedFor;
  bool set = false;
  ImVec2 size, pos;
  if (g_bindsSet[2] > -0.5f) {  // autorun bindwin_set (w <= 0: back to the default)
    if (g_bindsSet[2] > 0) {
      size = ImVec2(g_bindsSet[2] * ds.x, g_bindsSet[3] * ds.y);
      pos = ImVec2(g_bindsSet[0] * ds.x, g_bindsSet[1] * ds.y);
    } else {
      g_cfg.bindsW = 0;
    }
    g_bindsSet[2] = -1;
    set = g_cfg.bindsW > 0 || size.x > 0;
    if (!set) placed = false;
  }
  if (!set && (!placed || g_cfg.bindsW != placedW || placedFor.x != ds.x || placedFor.y != ds.y)) {
    if (g_cfg.bindsW > 0) {
      size = ImVec2(g_cfg.bindsW * ds.x, g_cfg.bindsH * ds.y);
      pos = ImVec2(g_cfg.bindsX * ds.x, g_cfg.bindsY * ds.y);
    } else {  // first opening: centred, sized for 1080p (most of it fits without scrolling)
      size = ImVec2(std::min(kBindsW * ss, ds.x * 0.96f), std::min(kBindsH * ss, ds.y * 0.96f));
      pos = ImVec2((ds.x - size.x) * 0.5f, (ds.y - size.y) * 0.5f);
    }
    set = true;
  }
  if (set) {
    placed = true;
    placedFor = ds;
    placedW = g_cfg.bindsW;
    ImGui::SetNextWindowSize(size, ImGuiCond_Always);
    ImGui::SetNextWindowPos(pos, ImGuiCond_Always);
  }
  float minW = std::min(ds.x, P(kBindsColCss) + P(12));
  ImGui::SetNextWindowSizeConstraints(ImVec2(minW, std::min(ds.y, 200 * ss)), ds);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
  ImGui::PushStyleColor(ImGuiCol_WindowBg, kBindsBg);
  bool vis = ImGui::Begin("##DmCPTKeyBindings", nullptr,
                          ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar |
                              ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings);
  ImGui::PopStyleColor();
  // above the menu window (also after a click on the menu), but not above a dropdown the menu opened
  if (!ui::AnyPopupOpen()) ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
  if (vis) {
    ImFont* font = ImGui::GetFont();
    ImGui::SetWindowFontScale(ui::FontScale(font, P(13)));
    ImVec2 p = ImGui::GetWindowPos(), sz = ImGui::GetWindowSize();
    ImVec2 np(std::max(0.0f, std::min(p.x, ds.x - sz.x)), std::max(0.0f, std::min(p.y, ds.y - sz.y)));
    if (np.x != p.x || np.y != p.y) ImGui::SetWindowPos(np);
    if (!ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
      float fx = np.x / ds.x, fy = np.y / ds.y, fw = sz.x / ds.x, fh = sz.y / ds.y;
      if (std::fabs(fx - g_cfg.bindsX) > 0.001f || std::fabs(fy - g_cfg.bindsY) > 0.001f ||
          std::fabs(fw - g_cfg.bindsW) > 0.001f || std::fabs(fh - g_cfg.bindsH) > 0.001f) {
        g_cfg.bindsX = fx, g_cfg.bindsY = fy, g_cfg.bindsW = fw, g_cfg.bindsH = fh;
        placedW = fw;
        MarkConfigDirty();
      }
    }
    ImDrawList* bg = ImGui::GetBackgroundDrawList();
    for (int i = 1; i <= 8; ++i) {
      float e = P(4.0f * i);
      bg->AddRectFilled(ImVec2(np.x - e * 0.5f, np.y - e * 0.25f + P(10)),
                        ImVec2(np.x + sz.x + e * 0.5f, np.y + sz.y + e * 0.5f + P(10)), IM_COL32(0, 0, 0, 14));
    }
    // the window's own hint: the menu's hint is put back at the end
    std::string menuHint = ui::Hint();
    ui::SetHint(g_bindsHint);
    BindsHeader(np, sz.x);
    std::vector<std::string> lines;
    const std::string& hint = ui::Hint();
    std::string shown = hint.empty() ? "Point at a line to see what it does." : hint;
    float hintH = g_cfg.hideHints ? 0 : HintHeight(shown, sz.x, &lines, kBindsHintLines);
    float fpx = P(11), footH = P(6) * 2 + fpx * 1.3f;
    float listH = std::max(P(40), np.y + sz.y - ImGui::GetCursorScreenPos().y - hintH - footH);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, std::max(3.0f, P(6)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, P(2)));
    ImGui::BeginChild("##blist", ImVec2(sz.x, listH), ImGuiChildFlags_AlwaysUseWindowPadding, 0);
    ImGui::PopStyleVar(2);
    {
      std::vector<BindSection> secs = BindSections();
      float avail = ImGui::GetContentRegionAvail().x;
      int cols = std::max(1, std::min({3, (int)secs.size(), (int)(avail / P(kBindsColCss))}));
      g_bindsCols = cols;
      std::vector<float> hs;
      for (const auto& sc : secs) hs.push_back(SectionCss(sc));
      std::vector<int> colOf = SplitColumns(hs, cols);
      auto lk = features::Lock();
      features::Data& d = features::D();
      ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(0, 0));
      if (ImGui::BeginTable("##bcols", cols, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableNextRow();
        for (int c = 0; c < cols; ++c) {
          ImGui::TableSetColumnIndex(c);
          for (size_t si = 0; si < secs.size(); ++si) {
            if (colOf[si] != c) continue;
            const BindSection& sc = secs[si];
            ImGui::PushID(sc.tab);
            ui::Section(sc.tab);
            for (const BindGroup& g : sc.groups) {
              ui::Group(g.name);
              ImGui::PushID(g.name);
              for (const char* id : g.ids) {
                int i = FeatureIndex(id);
                if (i < 0 || i >= (int)d.binds.size()) continue;
                features::Feature* f = features::All()[i];
                hotkeys::Bind* b = &d.binds[i];
                ui::KeyState st = KeyStateOf(b);
                std::string desc = f->help;
                std::string keyDesc;
                if (st == ui::KeyState::Waiting)
                  keyDesc = "Press a key or a gamepad button combination now. Esc cancels (or click the box again).";
                else
                  keyDesc = std::string("Click, then press a key or a gamepad button combination for ") + f->name + ".";
                if (st == ui::KeyState::Conflict) {
                  std::string other = UsedAlsoBy(b);
                  std::string c2 = "\nThis key is used twice" + (other.empty() ? std::string(".") : ": also " + other + ".");
                  desc += c2;
                  keyDesc += c2;
                }
                int r = ui::KeyCell(id, f->name, hotkeys::Text(*b), st, desc, keyDesc);
                if (r == 1) {
                  if (hotkeys::CaptureTarget() == b) hotkeys::CancelCapture();
                  else hotkeys::BeginCapture(b);
                } else if (r == 2) {
                  if (hotkeys::CaptureTarget() == b) hotkeys::CancelCapture();
                  *b = {};
                  features::MarkDirty();
                  LOG("bindwin: key of %s cleared", id);
                }
              }
              ImGui::PopID();
            }
            ui::Space(8);
            ImGui::PopID();
          }
        }
        ImGui::EndTable();
      }
      ImGui::PopStyleVar();
    }
    ImGui::EndChild();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float line = std::max(1.0f, std::round(P(1)));
    float y = np.y + sz.y - hintH - footH;
    if (!g_cfg.hideHints) {
      dl->AddRectFilled(ImVec2(np.x, y), ImVec2(np.x + sz.x, y + line), IM_COL32(0x2A, 0x2A, 0x2A, 255));
      float px = P(12), lh = px * 1.55f;
      for (size_t i = 0; i < lines.size(); ++i)
        ui::Text(dl, ui::F::Mono, px, ImVec2(np.x + P(10), y + P(7) + i * lh + (lh - px) * 0.5f),
                 hint.empty() ? ui::kOff : ui::kSoft, lines[i].c_str());
    }
    // how to set / clear a key: always shown
    float fy = np.y + sz.y - footH;
    dl->AddRectFilled(ImVec2(np.x, fy), ImVec2(np.x + sz.x, fy + line), IM_COL32(0x2A, 0x2A, 0x2A, 255));
    const char* how = "Click a key box, then press a key or a gamepad button combination (Esc cancels). "
                      "\xC3\x97 next to a key clears it.";
    ui::Text(dl, ui::F::Mono, fpx, ImVec2(np.x + P(10), fy + P(6)), ui::kText2,
             ui::Ellipsize(ui::F::Mono, fpx, how, sz.x - P(20)).c_str());
    g_bindsHint = ui::Hint();
    ui::SetHint(menuHint);
  }
  ImGui::End();
  ImGui::PopStyleVar(3);
}

// Autorun "bindlayout": the bindable features each of the five tabs drew last time (group, order) against the
// layout. Render thread; every tab must have been drawn once (autorun: menu 1 <tab>).
std::atomic<bool> g_checkLayout{false};
void CheckBindLayout() {
  int bad = 0;
  for (const BindSection& s : BindLayout()) {
    std::vector<std::string> want, got;
    for (const BindGroup& g : s.groups)
      for (const char* id : g.ids)
        if (Bindable(id)) want.push_back(ui::Upper(g.name) + "/" + id);
    auto it = g_seen.find(s.tab);
    if (it == g_seen.end()) {
      LOG("bindlayout: %s - tab not drawn yet", s.tab);
      ++bad;
      continue;
    }
    for (const auto& x : it->second)
      if (Bindable(x.second.c_str())) got.push_back(ui::Upper(x.first) + "/" + x.second);
    if (want == got) {
      LOG("bindlayout: %s OK (%zu keys, same groups and order as the tab)", s.tab, want.size());
    } else {
      ++bad;
      std::string a, b;
      for (const auto& x : want) a += x + " ";
      for (const auto& x : got) b += x + " ";
      LOG("bindlayout: %s DIFFERS", s.tab);
      LOG("bindlayout:   layout: %s", a.c_str());
      LOG("bindlayout:   tab:    %s", b.c_str());
    }
  }
  std::set<std::string> listed;
  for (const BindSection& s : BindLayout())
    for (const BindGroup& g : s.groups)
      for (const char* id : g.ids) listed.insert(id);
  for (features::Feature* f : features::All())
    if (!f->noBind && !listed.count(f->id)) LOG("bindlayout: %s has a key but is not in the layout", f->id), ++bad;
  LOG("bindlayout: %s", bad ? "DIFFERENCES FOUND" : "all OK");
}

// ------------------------------------------------------------------ Hotkeys tab
void PresetEditor(features::Preset& ps, int pi, int& removeAt, int& toggleAt) {
  const auto& all = features::All();
  char name[64];
  snprintf(name, sizeof name, "%s", ps.name.c_str());
  if (ui::TextField(("pname" + std::to_string(pi)).c_str(), "Name", name, sizeof name, "Preset", "The preset's name.") && name[0]) {
    ps.name = name;
    features::MarkDirty();
  }
  BindRow(("pkey" + std::to_string(pi)).c_str(), "Key", "", &ps.bind, true,
          "The key or gamepad combination that turns this preset on and off.");
  std::vector<Btn> b(2);
  b[0].label = ps.active ? "Turn off" : "Turn on";
  b[0].desc = "Same as pressing the preset's key.";
  b[1].label = "Delete preset";
  b[1].desc = "Removes this preset.";
  int c = ui::Buttons(("pbtn" + std::to_string(pi)).c_str(), b);
  if (c == 0) toggleAt = pi;
  if (c == 1) removeAt = pi;
  ui::Info("Features in this preset (click to add or remove):");
  for (size_t i = 0; i < all.size(); ++i) {
    features::Feature* f = all[i];
    if (f->noBind) continue;
    ImGui::PushID(f->id);
    auto it = std::find_if(ps.items.begin(), ps.items.end(), [&](const features::PresetItem& x) { return x.id == f->id; });
    bool in = it != ps.items.end();
    RowOpt o;
    o.sub = true;
    o.desc = f->help;
    std::string label = std::string(f->name) + (f->action ? " (runs once when the preset turns on)" : "");
    if (ui::Toggle("in", label.c_str(), in, o)) {
      if (!in) {
        features::PresetItem item;
        item.id = f->id;
        for (size_t k = 0; k < f->params.size() && k < (size_t)features::kMaxParams; ++k) item.p[k] = f->params[k].def;
        ps.items.push_back(item);
      } else {
        ps.items.erase(it);
      }
      features::MarkDirty();
      it = std::find_if(ps.items.begin(), ps.items.end(), [&](const features::PresetItem& x) { return x.id == f->id; });
      in = it != ps.items.end();
    }
    if (in && it != ps.items.end())
      for (size_t k = 0; k < f->params.size() && k < (size_t)features::kMaxParams; ++k) {
        const features::ParamDef& d = f->params[k];
        ImGui::PushID((int)k);
        RowOpt po;
        po.sub = true;
        po.desc = d.help ? d.help : f->help;
        std::string pl = std::string("   ") + d.label;
        if (d.kind == features::ParamKind::Toggle) {
          if (ui::Toggle("p", pl.c_str(), it->p[k] != 0, po)) it->p[k] = it->p[k] != 0 ? 0.0f : 1.0f, features::MarkDirty();
        } else if (d.kind == features::ParamKind::Choice) {
          std::vector<ui::DropItem> ch;
          for (const char* c2 : d.choices) ch.push_back({c2});
          int r = ui::Drop("p", pl.c_str(), ch, (int)(it->p[k] + 0.5f), po);
          if (r >= 0) it->p[k] = (float)r, features::MarkDirty();
        } else {
          if (ui::Number("p", pl.c_str(), &it->p[k], SpecOf(d), std::fabs(it->p[k] - d.def) > 1e-4f, po)) features::MarkDirty();
        }
        ImGui::PopID();
      }
    ImGui::PopID();
  }
  ui::Space(4);
}

// ------------------------------------------------------------------ Runs tab
// Order (user, #16): Speedrun · Timers (LiveSplit ones first) · Best times (personal best, sum of best, best
// segments) · Look. Texts for players, short and plain.

// 1. Speedrun: Speedrun mode, the run to start (slot, difficulty, mission), Start run / Restart run / Reset time.
void SpeedrunGroup() {
  static bool first = true;
  if (first) {  // the slot list (the Saves tab reads it the same way)
    slots::Refresh();
    first = false;
  }
  const bool busy = speedrun::Busy();
  ui::Group("Speedrun");
  {
    RowOpt o;
    o.desc = kSpeedrunHelp;
    Seen("speedrun_mode");
    if (ui::Toggle("srmode", "Speedrun mode", features::SpeedrunMode(), o)) SwitchSpeedrun();
  }
  speedrun::Pick pk = speedrun::GetPick();
  bool changed = false;
  {
    std::vector<slots::SlotInfo> sl = slots::Slots();
    int n = std::max(5, slots::NumSlots());
    std::vector<ui::DropItem> items;
    for (int i = 0; i < n; ++i) {
      const slots::SlotInfo* si = nullptr;
      for (const auto& x : sl)
        if (x.index == i) si = &x;
      std::string t = "Slot " + std::to_string(i + 1) + " \xE2\x80\x94 ";
      if (!si || !si->used) t += "empty";
      else if (!si->error.empty()) t += "unreadable";
      else {  // like the game's slot screen: time played, highest mission unlocked, last played
        const savefile::InfoData& in = si->sum.info;
        t += si->sum.TimePlayed();
        if (in.valid && in.highestMission >= 0)
          t += std::string(" \xC2\xB7 Mission ") + std::to_string(in.highestMission) + " (" +
               savefile::DifficultyShort(in.highestDifficulty) + ")";
        if (in.valid && in.year > 0) {
          char d[40];
          snprintf(d, sizeof d, " \xC2\xB7 %02d:%02d %02d/%02d/%04d", in.hour, in.minute, in.day, in.month, in.year);
          t += d;
        }
      }
      items.push_back({t, si && si->used && si->error.empty() ? 0u : ui::kText2});
    }
    RowOpt o;
    o.desc = "The save slot you play the run on.";
    int r = ui::Drop("srslot", "Slot", items, std::clamp(pk.slot, 0, n - 1), o);
    if (r >= 0) pk.slot = r, changed = true;
  }
  const auto& ms = nav::Missions();
  int mi = 0;
  for (size_t i = 0; i < ms.size(); ++i)
    if (ms[i].id == pk.mission) mi = (int)i;
  {
    std::vector<ui::DropItem> di;
    for (int d = 0; d < nav::kDifficulties; ++d) di.push_back({nav::DifficultyName(d)});
    RowOpt o;
    o.desc = "The difficulty of the run.";
    if (!ms.empty() && ms[mi].secret) o.locked = true, o.lockText = "[set by the secret mission]";
    int r = ui::Drop("srdiff", "Difficulty", di, pk.difficulty, o);
    if (r >= 0) pk.difficulty = r, changed = true;
  }
  if (!ms.empty()) {
    std::vector<ui::DropItem> items;
    for (const nav::Mission& m : ms) {
      std::string n = m.name;
      if (size_t d = n.find(" - "); d != std::string::npos) n.replace(d, 3, " \xE2\x80\x93 ");
      items.push_back({n});
    }
    RowOpt o;
    o.desc = "Mission 1 for a full run. Any other mission to run just that one.";
    int r = ui::Drop("srmission", "Mission", items, mi, o);
    if (r >= 0) pk.mission = ms[r].id, changed = true;
  }
  if (changed) speedrun::SetPick(pk);
  {
    const char* save = "\nThe game saves when the mission starts, so Continue in this slot will start there too.";
    Seen("speedrun_start");
    Seen("speedrun_reset");
    std::vector<Btn> b(3);
    b[0].label = "Start run";
    b[0].kind = BtnKind::Primary;
    b[0].desc = std::string("Loads the slot and starts the mission. The time starts "
                            "from zero.") + save;
    b[1].label = "Restart run";
    b[1].desc = std::string("Starts the same run again from zero. Your best times stay. Reset your LiveSplit too "
                            "(its Reset key).") + save;
    if (busy)
      for (int i = 0; i < 2; ++i) b[i].kind = BtnKind::Disabled, b[i].why = "a run is being started";
    b[2] = ActionBtn("timer_reset", "Reset time");
    int c = ui::Buttons("srrun", b);
    if (c == 2) {
      RunAction("timer_reset", b[2]);
    } else if (c >= 0) {
      if (b[c].kind == BtnKind::Disabled) Say(b[c].label + ": a run is being started");
      else speedrun::StartRun(c == 1);
    }
  }
  speedrun::Status st = speedrun::LastStatus();
  if (!st.text.empty()) ui::Info(st.text, st.kind == 1 ? ui::kOk : st.kind == 2 ? ui::kErr : ui::kWarn);
}

// 2. Timers: the two LiveSplit (leaderboard) ones first, then the others.
void TimersGroup() {
  ui::Group("Timers");
  FeatToggle("timer_run_ls");
  FeatToggle("timer_mission_ls");
  FeatToggle("timer_mission_igt");
  FeatToggle("timer_run_rta");
  FeatToggle("timer_total_igt");
}

// 3. Best times, two groups (user, #16: PB and SoB apart, both added up the same way): Personal best (total + each
// mission's PB segment), Sum of best (total + each mission's best segment). Menu only, never on the game screen.

// A mission picker with a time column + a time field + Save / Clear. maps: what is picked (map names or mission ids);
// get/set read and write the time (ms, -1 = none).
void TimeEditor(const char* id, const std::vector<std::string>& keys, const std::vector<std::string>& labels,
                const char* field, const std::string& pickHint, const std::string& fieldHint,
                const std::function<double(const std::string&)>& get,
                const std::function<void(const std::string&, double)>& set) {
  if (keys.empty()) return;
  static std::map<std::string, int> picks, filled;
  static std::map<std::string, std::string> bufs;
  int& pick = picks[id];
  int& filledFor = filled.try_emplace(id, -1).first->second;
  if (pick < 0 || pick >= (int)keys.size()) pick = 0;
  std::vector<ui::DropItem> items;
  size_t wid = 0;  // the times in one column (mono font)
  for (const std::string& l : labels) wid = std::max(wid, l.size());
  for (size_t i = 0; i < keys.size(); ++i) {
    double t = get(keys[i]);
    std::string l = labels[i];
    l.append(wid - l.size() + 3, ' ');
    items.push_back({l + (t >= 0 ? timers::Format(t) : "--:--"), t >= 0 ? 0u : ui::kText2});
  }
  RowOpt o;
  o.desc = pickHint;
  int r = ui::Drop((std::string(id) + "m").c_str(), "Mission", items, pick, o);
  if (r >= 0 && r != pick) pick = r;
  char buf[32];
  if (filledFor != pick) {
    double t = get(keys[pick]);
    bufs[id] = t >= 0 ? timers::Format(t) : "";
    filledFor = pick;
  }
  snprintf(buf, sizeof buf, "%s", bufs[id].c_str());
  if (ui::TextField((std::string(id) + "t").c_str(), field, buf, sizeof buf, "1:23.456", fieldHint)) bufs[id] = buf;
  std::vector<Btn> b(2);
  b[0].label = "Save";
  b[0].desc = "Saves the typed time.";
  b[1].label = "Clear";
  b[1].desc = "Removes this mission's time.";
  int c = ui::Buttons((std::string(id) + "b").c_str(), b);
  std::string name = labels[pick].substr(0, labels[pick].find(' '));
  if (c == 0) {
    double v = 0;
    if (timers::ParseTime(bufs[id], &v)) {
      set(keys[pick], v);
      bufs[id] = timers::Format(v);
      Say(name + ": " + field + " " + timers::Format(v));
    } else {
      Say("Type the time like 1:23.456");
    }
  } else if (c == 1) {
    set(keys[pick], -1);
    bufs[id].clear();
    Say(name + ": " + field + " cleared");
  }
}

std::string MissionLabel(const std::string& mapOrId) {  // "M05 · Under Watch"
  int i = nav::FindMission(mapOrId);
  const auto& ms = nav::Missions();
  if (i < 0)
    for (size_t k = 0; k < ms.size(); ++k)
      if (ms[k].id == mapOrId) i = (int)k;
  if (i < 0) return mapOrId;
  const nav::Mission& m = ms[i];
  size_t d = m.name.find(" - ");
  return m.id + " \xC2\xB7 " + (d == std::string::npos ? m.name : m.name.substr(d + 3));
}

// A total that adds up 20 mission times (personal best, sum of best): the time, "(N of 20 missions)" while some
// are missing (the hint lists them).
void TotalRow(const char* id, const char* label, const timers::SumOfBest& t, std::string desc) {
  RowOpt o;
  std::string right = t.ms >= 0 ? timers::Format(t.ms) : "--:--";
  if (t.have < t.total) {
    right += "  (" + std::to_string(t.have) + " of " + std::to_string(t.total) + " missions)";
    std::string miss;
    for (const std::string& m : t.missing) miss += (miss.empty() ? "" : ", ") + MissionLabel(m).substr(0, 3);
    desc += "\nNo time yet: " + miss + ".";
  }
  o.desc = desc;
  ui::Plain(id, label, right, t.have == t.total ? ui::kWhite : ui::kText2, o);
}

void BestTimesGroups() {
  std::vector<std::string> story = timers::StoryMaps(), storyLabels;
  for (const std::string& m : story) storyLabels.push_back(MissionLabel(m));

  ui::Group("Personal best");
  timers::RunInfo ri = timers::Run();
  if (ri.finished)
    ui::Info("Run finished: " + timers::Format(ri.game) + (ri.newPb ? "  -  new personal best!" : ""),
             ri.newPb ? IM_COL32(0x16, 0xA6, 0xFF, 255) : ui::kText2);
  TotalRow("pb", "Personal best", timers::PersonalBest(),
           "Your best full run, from Mission 1 to the end of Vergil in Mission 20: its 20 mission times added up. "
           "A faster full run replaces them by itself.");
  TimeEditor("pbseg", story, storyLabels, "PB segment",
             "Each mission's time in your personal best. The game screen compares your run with them: red when a "
             "mission is slower, the + / - next to IGT.",
             "Type the mission's time like 5:51.923, then press Save.",
             [](const std::string& k) { return timers::PbSegment(k); },
             [](const std::string& k, double v) { timers::SetPbSegment(k, v); });

  ui::Group("Sum of best");
  TotalRow("sob", "Sum of best", timers::SoB(),
           "Your best time of each story mission, added up: the best run you could do. Secret missions do not "
           "count. Fills in by itself as you play.");
  TimeEditor("bestsplit", story, storyLabels, "Best segment",
             "Your best time of each mission. Sum of best adds them up; on the game screen a mission faster than "
             "this is yellow.",
             "Type the mission's best time like 5:51.923, then press Save.",
             [](const std::string& k) { return timers::BestSplit(k); },
             [](const std::string& k, double v) { timers::SetBestSplit(k, v); });
}

// 4. Look: background, place.
void LookGroup() {
  ui::Group("Look");
  float v = std::round(timers::Background() * 100.0f);
  ui::NumSpec n;
  n.min = 0, n.max = 100, n.step = 10, n.def = 0, n.hardMax = 100, n.integer = true, n.unit = "%";
  RowOpt o;
  o.desc = "A dark box behind the timers: 0% = none, 100% = black.";
  if (ui::Number("tbg", "Background", &v, n, v > 0.5f, o)) timers::SetBackground(v / 100.0f);
  std::vector<Btn> bp = {ActionBtn("timer_reset_position", "Reset position")};
  if (ui::Buttons("timerpos", bp) == 0) timers::ResetPosition();  // at once (render thread anyway)
}

void TabRuns() {
  SpeedrunGroup();
  TimersGroup();
  BestTimesGroups();
  LookGroup();
}

// ------------------------------------------------------------------ Save states tab (#29)
struct ThumbTex {
  void* tex = nullptr;
  unsigned gen = 0;
};
ThumbTex g_thumbTex[savestate::kSlotCount];

std::string Size(uint64_t b) {
  char t[32];
  if (b >= (1000ull << 20)) snprintf(t, sizeof t, "%.1f GB", b / 1073741824.0);
  else snprintf(t, sizeof t, "%.0f MB", b / 1048576.0);
  return t;
}

// "M02 – Home Truths" and "After checkpoint: Study Room" (the game's checkpoint at the save, named as in the
// Practice tab's list).
void SlotWhere(const savestate::SlotView& v, std::string* mission, std::string* place) {
  int mi = nav::FindMission(v.map);
  if (mi >= 0) {
    const nav::Mission& m = nav::Missions()[mi];
    *mission = ShortMission(m.name);
    int pi = v.checkpoint.empty() ? -1 : nav::FindPoint(mi, v.checkpoint);
    *place = v.checkpoint.empty() ? std::string("From the mission start")
                                  : "After checkpoint: " + (pi >= 0 ? m.points[pi].name : nav::NiceName(v.checkpoint));
    return;
  }
  int dr = nav::FindDevRoom(v.map);
  *mission = dr >= 0 ? nav::DevRooms()[dr].name : v.map;
  *place = v.map;
}

std::string Pct(float v, float mx) {
  if (mx <= 0) return "?";
  return std::to_string((int)std::lround(std::max(0.0f, std::min(1.0f, v / mx)) * 100)) + "%";
}

void TabSaveStates() {
  const bool on = savestate::Armed(), sr = features::SpeedrunMode();
  savestate::MemView mem = savestate::Memory();
  // ---- status
  if (!savestate::Available()) {
    ui::Info("Save states can't work with this game version.", ui::kWarn);
  } else if (on) {
    std::string t = "On \xC2\xB7 slots use " + Size(mem.storeBytes + mem.rawBytes);
    if (mem.oldOpenings > 0)  // each keeps the level as it was loaded then (~0.4 GB of the game's memory)
      t += " \xC2\xB7 " + std::to_string(mem.oldOpenings) + (mem.oldOpenings == 1 ? " keeps" : " keep") +
           " an earlier level load";
    t += " \xC2\xB7 " + Size(mem.freeBytes) + " game memory free";
    ui::Info(t, mem.freeBytes && mem.freeBytes < (900ull << 20) ? ui::kWarn : ui::kOk);
  } else {
    ui::Info("Save states are off.", ui::kText2);
  }
  // ---- the switch (read at the game start)
  ui::Group("Save states");
  {
    RowOpt o;
    o.desc = "Save and load any moment, like an emulator (on by default). Applies after a game restart. Slots last "
             "until you quit the game. Off: the game runs as if the tool had no save states.";
    if (ui::Toggle("ss_enable", "Enable save states", g_cfg.saveStates, o)) {
      g_cfg.saveStates = !g_cfg.saveStates;
      MarkConfigDirty();
      LOG("menu: Enable save states %s (after a restart)", g_cfg.saveStates ? "on" : "off");
    }
    if (g_cfg.saveStates != on && savestate::Available())
      ui::Info(on ? "Applies after game restart: save states turn off then." : "Applies after game restart: restart "
                    "the game to use save states.", ui::kWarn);
    RowOpt n;
    n.desc = "A small message at the top left of the screen when you save or load with a key (\"Saved to slot 2\", or "
             "why it did not work). Off: no message on the screen; the menu's status line still shows it.";
    if (ui::Toggle("ss_notices", "Show messages on screen", g_cfg.saveStateNotices, n)) {
      g_cfg.saveStateNotices = !g_cfg.saveStateNotices;
      MarkConfigDirty();
    }
  }
  // ---- slots
  ui::Group("Slots");
  std::string keyLoad[savestate::kSlotCount], keySave[savestate::kSlotCount];
  {
    auto lk = features::Lock();
    const auto& all = features::All();
    for (size_t i = 0; i < all.size() && i < features::D().binds.size(); ++i)
      for (int k = 0; k < savestate::kSlotCount; ++k) {
        std::string n = std::to_string(k + 1);
        if (!strcmp(all[i]->id, ("ss_load_" + n).c_str())) keyLoad[k] = hotkeys::Text(features::D().binds[i]);
        if (!strcmp(all[i]->id, ("ss_save_" + n).c_str())) keySave[k] = hotkeys::Text(features::D().binds[i]);
      }
  }
  if (!on) {
    for (int k = 0; k < savestate::kSlotCount; ++k) {  // the KEY BINDINGS order check needs the tab's keys
      Seen(("ss_load_" + std::to_string(k + 1)).c_str());
      Seen(("ss_save_" + std::to_string(k + 1)).c_str());
    }
    ui::Info(g_cfg.saveStates ? "The 5 slots are here after you restart the game."
                              : "Turn on \"Enable save states\" and restart the game to get 5 slots: F5-F9 load a "
                                "slot, Alt+F5-F9 save into it (keys: Hotkeys tab).",
             ui::kText2);
    return;
  }
  bool any = false;
  for (int k = 0; k < savestate::kSlotCount; ++k) {
    savestate::SlotView v = savestate::SlotInfo(k);
    any |= v.valid;
    ThumbTex& tt = g_thumbTex[k];
    {
      std::vector<uint8_t> px;
      int w = 0, h = 0;
      if (savestate::Thumb(k, &tt.gen, &px, &w, &h)) {
        d3d9hook::ReleaseTexture(tt.tex);
        tt.tex = w > 0 ? d3d9hook::CreateTextureBGRA(px.data(), w, h) : nullptr;
      }
    }
    std::string n = std::to_string(k + 1), ld = "ss_load_" + n, sv = "ss_save_" + n;
    std::string kl = keyLoad[k].empty() ? "no key" : keyLoad[k], ks = keySave[k].empty() ? "no key" : keySave[k];
    ui::SaveSlotSpec sp;
    sp.number = k + 1;
    sp.keys = kl + " load \xC2\xB7 " + ks + " save";
    sp.empty = !v.valid;
    sp.thumb = v.valid ? (ImTextureID)(uintptr_t)tt.tex : 0;
    sp.locked = sr;
    sp.lockText = sr ? kSpeedrunLock : "";
    std::string mission, place;
    if (v.valid) {
      SlotWhere(v, &mission, &place);
      char t[96];
      snprintf(t, sizeof t, "%02d:%02d \xC2\xB7 HP %s \xC2\xB7 DT %s", v.hour, v.minute, Pct(v.hp, v.hpMax).c_str(),
               Pct(v.dt, v.dtMax).c_str());
      sp.line1 = mission;
      sp.line2 = place;
      sp.line3 = t;
      sp.desc = "Slot " + n + ": " + mission + ", " + place + ", saved at " + std::string(t, 5) + ". HP " +
                std::to_string((int)v.hp) + " / " + std::to_string((int)v.hpMax) + ".\nLoad: " + kl + ". Save over it: " + ks +
                ".\nSlots last until you quit the game.";
    } else {
      sp.note = v.dropWhy.empty() ? "" : "Emptied: " + v.dropWhy;
      sp.desc = "Slot " + n + " is empty. Save into it: " + ks + ".";
    }
    Btn bl = ActionBtn(ld.c_str(), "Load", BtnKind::Normal, v.valid ? "" : "the slot is empty",
                       ("Brings back slot " + n + " exactly as it was saved: Dante, enemies, the level.\nKeyboard: " + kl)
                           .c_str());
    Btn bs = ActionBtn(sv.c_str(), "Save", BtnKind::Normal, "",
                       ("Saves this moment into slot " + n + (v.valid ? " (replaces what is in it)." : ".") +
                        "\nKeyboard: " + ks).c_str());
    Btn be;
    be.label = "Empty";
    be.desc = "Deletes slot " + n + " and frees the memory it uses.";
    if (!v.valid) be.kind = BtnKind::Disabled, be.why = "the slot is empty";
    sp.btns = {bs, bl, be};
    int c = ui::SaveSlot(("slot" + n).c_str(), sp);
    if (c == 0) RunAction(sv.c_str(), bs);
    if (c == 1) RunAction(ld.c_str(), bl);
    if (c == 2) {
      if (be.kind == BtnKind::Disabled) Say("Empty: the slot is empty");
      else savestate::Request(3, k);
    }
  }
  ui::Space(4);
  Btn ea;
  ea.label = "Empty all";
  ea.desc = "Deletes every slot and frees the memory they use.";
  if (!any) ea.kind = BtnKind::Disabled, ea.why = "all slots are empty";
  if (ui::Buttons("ssall", {ea}) == 0) {
    if (ea.kind == BtnKind::Disabled) Say("Empty all: all slots are empty");
    else savestate::Request(4, 0);
  }
  ui::Info(std::string("F5-F9 load slots 1-5, Alt+F5-F9 save into them (change the keys in the Hotkeys tab). ") +
           (mem.packing ? "Packing a new slot..." : ""));
}

void TabHotkeys() {
  ui::Info("The only place to set keys. Press once = on, again = off. Keys do nothing while the menu is open.");
  if (features::SpeedrunMode())
    ui::Info("Speedrun mode: keys of cheats and presets do nothing now. Speedrun and Runs keys work.", ui::kOk);
  {
    std::vector<Btn> b(1);
    b[0].label = g_cfg.bindsOpen ? "Close key bindings window" : "Open key bindings window";
    b[0].kind = BtnKind::Primary;
    b[0].desc = "A window with the keys of every feature of all tabs, in the order of the tabs. Click a key box "
                "there, then press a key or a gamepad button combination.";
    if (ui::Buttons("bindswin", b) == 0) {
      g_cfg.bindsOpen = !g_cfg.bindsOpen;
      if (!g_cfg.bindsOpen) CancelWindowCapture();
      MarkConfigDirty();
      LOG("menu: key bindings window %s (button)", g_cfg.bindsOpen ? "opened" : "closed");
    }
  }

  ui::Group("Presets");
  ui::Info("A preset turns several features on with one key, with its own values. Buttons from Practice and "
           "Enemies run once when the preset turns on.");
  static std::set<std::string> expanded;
  auto lk = features::Lock();
  features::Data& d = features::D();
  int removeAt = -1, toggleAt = -1;
  for (size_t pi = 0; pi < d.presets.size(); ++pi) {
    features::Preset& ps = d.presets[pi];
    ImGui::PushID((int)pi);
    std::string key = hotkeys::Text(ps.bind);
    std::string list;
    for (const features::PresetItem& it : ps.items)
      if (features::Feature* f = features::Find(it.id)) {
        std::string one = f->name;
        if (!f->params.empty() && f->params[0].kind == features::ParamKind::Slider) one += " " + f->params[0].Text(it.p[0]);
        list += (list.empty() ? "" : " + ") + one;
      }
    bool open = expanded.count(ps.name) > 0;
    std::vector<Btn> b(1);
    b[0].label = open ? "Close" : "Edit";
    b[0].desc = "Change the name, key and features of this preset.";
    RowOpt o;
    o.desc = "Click to turn the preset on or off.\n" + ps.name + " = " + (list.empty() ? "nothing yet" : list) + ".";
    std::string label = ps.name + (key.empty() ? "" : "   [" + key + "]");
    bool srLock = features::SpeedrunMode() && !ps.active;
    if (srLock) o.desc += "\nOff in Speedrun mode.";
    int r = ui::ListRow("preset", label, ps.active ? "[ON]" : srLock ? kSpeedrunLock : "[off]",
                        ps.active ? ui::kWhite : srLock ? ui::kLocked : ui::kOff, b, o);
    if (r == -2) toggleAt = (int)pi;
    if (r == 0) {
      if (open) expanded.erase(ps.name); else expanded.insert(ps.name);
      open = !open;
    }
    if (open || g_forceDetails) PresetEditor(ps, (int)pi, removeAt, toggleAt);
    ImGui::PopID();
  }
  if (toggleAt >= 0) features::TogglePreset(toggleAt);
  if (removeAt >= 0) {
    if (hotkeys::CaptureTarget() == &d.presets[removeAt].bind) hotkeys::CancelCapture();
    expanded.erase(d.presets[removeAt].name);
    d.presets.erase(d.presets.begin() + removeAt);
    features::MarkDirty();
  }
  std::vector<Btn> nb(1);
  nb[0].label = "+ New preset";
  nb[0].desc = "Adds an empty preset.";
  if (ui::Buttons("newpreset", nb) == 0) {
    if (hotkeys::Capturing()) hotkeys::CancelCapture();  // the vector may move
    features::Preset p;
    p.name = "Preset " + std::to_string(d.presets.size() + 1);
    d.presets.push_back(p);
    expanded.insert(p.name);
    features::MarkDirty();
  }
}

// ------------------------------------------------------------------ Settings tab
std::string GameVersionText(ImU32* col) {
  if (GameVersionKnown()) {
    if (col) *col = ui::kOk;
    return std::string("Game ") + GetGameVersion().label + " detected";
  }
  if (col) *col = ui::kWarn;
  return "Game version undetected (still can use tool)";
}

void TabSettings() {
  ui::Group("Menu");
  BindRow("menukey", "Open / close menu", "", &g_cfg.menuKey, false,
          "The key that opens and closes this menu. Click Bind, then press any key or gamepad button combination.");
  RowOpt o;
  o.desc = "The game freezes when you open the tool and goes on when you close it.";
  {
    RowOpt po = o;
    if (features::SpeedrunMode())
      po.locked = true, po.lockText = kSpeedrunLock, po.desc += "\nOff in Speedrun mode: a pause would not be fair in a run.";
    if (ui::Toggle("pause", "Pause the game while the menu is open", g_cfg.pauseInMenu && !features::SpeedrunMode(), po))
      g_cfg.pauseInMenu = !g_cfg.pauseInMenu, MarkConfigDirty();
  }
  o.desc = "Hides the box at the bottom of the menu that explains each line.";
  if (ui::Toggle("nohints", "Disable hints", g_cfg.hideHints, o)) g_cfg.hideHints = !g_cfg.hideHints, MarkConfigDirty();
  {
    std::vector<ui::DropItem> items;
    for (const ui::Theme& t : ui::kThemes) items.push_back({t.name});
    RowOpt co;
    co.desc = "The colour of this menu and the tool's windows. Changes at once.";
    int r = ui::Drop("uicolour", "Interface colour", items, g_cfg.uiColour, co);
    if (r >= 0 && r != g_cfg.uiColour) {
      g_cfg.uiColour = r;
      MarkConfigDirty();
      LOG("menu: interface colour %s", ui::kThemes[r].key);
    }
  }
  {
    std::vector<Btn> b(1);
    b[0].label = "Reset window size and position";
    b[0].desc = "Puts the menu window back to its default place and size.";
    if (ui::Buttons("resetwin", b) == 0) {
      g_cfg.winX = g_cfg.winY = g_cfg.winW = g_cfg.winH = g_cfg.winWide = 0;
      g_cfg.winTabH.clear();
      MarkConfigDirty();
      Say("Window reset");
    }
  }

  ui::Group("Game window");
  {
    // three switches, one of them on (user, #16); picking another restarts the game in it at once
    struct M {
      const char* id;
      const char* label;
      const char* desc;
    };
    const M modes[] = {
        {"wm_full", "Fullscreen", "The game's normal fullscreen."},
        {"wm_border", "Borderless",
         "Fullscreen in a window without borders. Alt+Tab is instant and other windows (LiveSplit, "
         "OBS) can stay on top of the game."},
        {"wm_window", "Window",
         "A normal window with a frame: move it and drag its edges to make it bigger or smaller (the picture "
         "stretches with it)."},
    };
    static bool restarting = false;
    for (int i = 0; i < 3; ++i) {
      RowOpt o;
      o.desc = std::string(modes[i].desc) +
               "\nPicking it restarts the game at once (a few seconds). Progress since the last checkpoint is lost.";
      if (restarting) o.locked = true, o.lockText = g_cfg.windowMode == i ? "[restarting...]" : "[off]";
      if (ui::Toggle(modes[i].id, modes[i].label, g_cfg.windowMode == i, o) && g_cfg.windowMode != i) {
        int was = g_cfg.windowMode;
        g_cfg.windowMode = i;
        if (winmode::RestartGame()) {
          restarting = true;
          Say(std::string("Restarting the game: ") + modes[i].label);
        } else {
          g_cfg.windowMode = was;
          SaveConfig();
          Say("Could not restart the game - nothing changed");
        }
      }
    }
  }

  ui::Group("Other");
  {
    // #30: the label stays the same (place, size, look), only when it is drawn changes
    RowOpt lo;
    lo.desc = "\"Practice Tool Active\" is not shown while you play. It shows only on loading screens and between "
              "missions (the results screen and the next mission's start screen) - and only if you used a cheat "
              "since the game started, as always.";
    if (ui::Toggle("labelload", "Show \"Practice Tool Active\" only on loading screens", g_cfg.labelLoadingOnly, lo))
      g_cfg.labelLoadingOnly = !g_cfg.labelLoadingOnly, MarkConfigDirty();
  }
  {
    RowOpt dm;
    dm.desc = "Optional. Lets you open the game's hidden DEBUG MENU, left in the game by its developers: Jump Menu "
              "and Console Commands (stat FPS, god mode, slow motion, kill all enemies, set difficulty...). Some "
              "of its buttons (Upgrades, Unlock All Missions, Give Gold Orbs...) change your save for good. "
              "Steam achievements stop for this session once it is opened.\n"
              "Open it in a mission: hold Angel + Demon and press Pause.\n"
              "Keyboard: hold Q + E, press Esc (your Angel / Demon / Pause keys).\n"
              "Gamepad: hold LT + RT, press Start.\n"
              "In the debug menu: arrows / left stick move, Enter / A picks, Esc / B goes back, "
              "Page Up / Page Down (LB / RB) switch the command page.";
    int av = devtools::DebugMenuAvailable();
    if (av == 0) dm.locked = true, dm.lockText = "[not in this game version]",
                 dm.desc = "This game version has no debug menu left in it.";
    else if (features::SpeedrunMode())
      dm.locked = true, dm.lockText = kSpeedrunLock, dm.desc += "\nOff in Speedrun mode.";
    if (ui::Toggle("debugmenu", "Unlock the game's debug menu", devtools::DebugMenuOn(), dm))
      devtools::SetDebugMenu(!devtools::DebugMenuOn()), MarkConfigDirty();
  }
  {
    RowOpt uo;
    uo.desc = "Once per game start the tool asks GitHub which version is the newest. If yours is older, UPDATE! appears at "
              "the top of the menu; nothing is downloaded until you click it. Off: the tool never goes online.";
    if (ui::Toggle("updates", "Check for updates", g_cfg.checkUpdates, uo)) {
      g_cfg.checkUpdates = !g_cfg.checkUpdates;
      MarkConfigDirty();
      updater::SettingChanged();
    }
  }
  o.desc = "Shows the Dev tab (dumps, logs). For testing.";
  if (ui::Toggle("devtab", "Show Dev tab", g_cfg.showDevTab, o)) g_cfg.showDevTab = !g_cfg.showDevTab, MarkConfigDirty();

  ui::Group("Config");
  ui::Info("Keys, values and presets are saved by themselves to DmCPracticeTool.json.");
  {
    std::vector<Btn> b(2);
    b[0].label = "Save config";
    b[0].desc = "Writes DmCPracticeTool.json now.";
    b[1].label = "Load config";
    b[1].desc = "Reads DmCPracticeTool.json again.";
    int c = ui::Buttons("cfg", b);
    if (c == 0) Say(SaveConfig() ? "Config saved" : "Could not write the config");
    if (c == 1) Say(LoadConfig() ? "Config loaded" : "Could not read the config");
  }

  ui::Group("Compatibility report");
  ui::Info(GameVersionKnown() ? "Something does not work on your game build? Create a report and send it to us."
                              : "The tool does not know your game version. Create a report and send it to us, so we "
                                "can add it.",
           GameVersionKnown() ? ui::kText2 : ui::kWarn);
  {
    std::vector<Btn> b(2);
    b[0].label = "Create report";
    b[0].desc = "Writes DmCPT_compat_report.txt next to the game: which game version you have and what the tool "
                "finds in it. Only reads, changes nothing.";
    if (compat::Busy()) b[0].kind = BtnKind::Disabled, b[0].why = "working";
    b[1].label = "Open report folder";
    b[1].desc = "Shows the report file.";
    int c = ui::Buttons("compat", b);
    if (c == 0 && b[0].kind != BtnKind::Disabled) compat::CreateReportAsync();
    if (c == 1) slots::OpenFolder(util::ExeDir());
    std::string res = compat::LastResult();
    if (!res.empty()) ui::Info(res, compat::Busy() ? ui::kWarn : ui::kOk);
  }

  ui::Group("About");
  {
    RowOpt a;
    a.desc = std::string("github.com/billymooreq/DmC-DevilMayCry-Practice-tool");
    std::string line = std::string("DmC Practice Tool v") + kToolVersion + " \xC2\xB7 " + GameVersionText(nullptr);
    if (ui::Plain("about", line.c_str(), "", ui::kText2, a)) g_candy = !g_candy;
    if (g_candy) {
      float w = 0, h = 0;
      ImTextureID t = ui::Razium(&w, &h);
      if (ui::Picture("candy", t, w, h, "you found mekarazium")) g_candy = false;
    }
    std::vector<Btn> b(1);
    b[0].label = "GitHub";
    b[0].desc = "Opens the tool's page: github.com/billymooreq/DmC-DevilMayCry-Practice-tool";
    if (ui::Buttons("github", b) == 0) {
      ShellExecuteA(nullptr, "open", kGitHub, nullptr, nullptr, SW_SHOWNORMAL);
      Say("Opened the GitHub page in your browser");
    }
  }
}

// ------------------------------------------------------------------ Unlocks tab
void UnknownBuildWarning() {
  if (!GameVersionKnown())
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(ui::kWarn),
                       "Your game version is not known to the tool: this may not work and could change your save\n"
                       "in a way the game does not expect. The backup is your way back.");
}

// "Save Unlocks": game functions on the game thread, main menu only, backup + confirmation first.
void TabUnlocks() {
  unlock::Status st = unlock::CurrentStatus();
  bool busy = unlock::Busy();
  bool canRun = st.state == unlock::State::Ready && !busy;
  std::string why;
  if (busy) {
    ui::Info("Working: an unlock is running.", ui::kWarn);
    why = "an unlock is running";
  } else if (st.state == unlock::State::Ready) {
    ui::Info("READY \xC2\xB7 main menu, save loaded. A backup of your save is made before any change.", ui::kOk);
  } else if (st.state == unlock::State::InMission) {
    why = "works only in the main menu";
    ui::Info("Works only in the main menu (now in " + st.map + "). Quit to the main menu.", ui::kWarn);
  } else if (st.state == unlock::State::NoSave) {
    why = "choose your save slot first";
    ui::Info("Choose your save slot in the main menu first (" + st.detail + ").", ui::kWarn);
  } else {
    why = unlock::StateText(st.state);
    ui::Info(std::string("Not ready: ") + unlock::StateText(st.state) + " (" + st.detail + ").", ui::kWarn);
  }
  static std::vector<unlock::Step> pending;
  static std::string pendingWhat;
  bool open = false, openSSS = false;
  auto mk = [&](const std::string& label, const std::string& desc, BtnKind k = BtnKind::Normal) {
    Btn b;
    b.label = label;
    b.desc = desc;
    b.kind = canRun ? k : BtnKind::Disabled;
    b.why = why;
    return b;
  };
  auto blockedSay = [&](const Btn& b) { Say(b.label + ": " + why); };
  {
    std::vector<Btn> b = {mk("Unlock all \xE2\x80\x94 100% save",
                             "Missions on all difficulties, story weapons, secret missions, keys, Lost Souls, skills, "
                             "max HP/DT, costumes, concept art. Ranks and play time are not changed.",
                             BtnKind::Big)};
    if (ui::Buttons("all", b) == 0) {
      if (!canRun) blockedSay(b[0]);
      else {
        pending.clear();
        for (int s = 0; s < unlock::StepCount; ++s) pending.push_back((unlock::Step)s);
        pendingWhat = "everything, like a 100% save: all missions on all difficulties, story weapons & abilities,\n"
                      "secret missions (completed), keys, lost souls, skills, max HP/DT, costumes, concept art.\n"
                      "Mission ranks and scores are not changed.";
        open = true;
      }
    }
  }
  ui::Group("Unlock one part");
  {
    std::vector<Btn> b;
    for (int s = 0; s < unlock::StepCount; ++s)
      b.push_back(mk(unlock::StepLabel((unlock::Step)s), std::string("Unlocks only: ") + unlock::StepLabel((unlock::Step)s) + "."));
    int c = ui::Buttons("parts", b);
    if (c >= 0) {
      if (!canRun) blockedSay(b[c]);
      else {
        pending = {(unlock::Step)c};
        pendingWhat = unlock::StepLabel((unlock::Step)c);
        open = true;
      }
    }
    std::vector<Btn> sv = {mk("Save now", "Saves the current state without unlocking anything.")};
    if (ui::Buttons("savenow", sv) == 0) {
      if (!canRun) blockedSay(sv[0]);
      else {
        pending.clear();
        pendingWhat = "nothing new - only save the current state";
        open = true;
      }
    }
  }
  ui::Group("Ranks");
  {
    std::vector<Btn> b = {mk("Set all ranks SSS\xE2\x80\xA6", "Sets every mission rank to SSS. This replaces your own ranks.")};
    if (ui::Buttons("sss", b) == 0) {
      if (!canRun) blockedSay(b[0]);
      else openSSS = true;
    }
    ui::Info("Replaces your mission ranks.");
  }
  if (open) ImGui::OpenPopup("Confirm unlock");
  if (openSSS) ImGui::OpenPopup("Confirm ranks SSS");
  float em = ImGui::GetFontSize();
  if (ImGui::BeginPopupModal("Confirm ranks SSS", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
    ImGui::Text("Set SSS on every completed mission (all difficulties) and every secret mission?");
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(ui::kWarn), "Your own ranks are overwritten. Scores and times stay as they are.");
    ImGui::Text("A backup copy of your save is made first (DmCPT_backups).");
    UnknownBuildWarning();
    if (ImGui::Button("Yes, set SSS and save", ImVec2(em * 14, 0))) {
      unlock::Run({unlock::RanksSSS}, true);
      ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(em * 8, 0))) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
  }
  if (ImGui::BeginPopupModal("Confirm unlock", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
    ImGui::Text("Unlock: %s", pendingWhat.c_str());
    ImGui::Text("This changes your save. A backup copy is made first (DmCPT_backups).");
    ImGui::Text("Steam achievements are blocked while it runs.");
    UnknownBuildWarning();
    if (ImGui::Button("Yes, unlock and save", ImVec2(em * 14, 0))) {
      unlock::Run(pending, true);
      ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(em * 8, 0))) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
  }
  for (const std::string& l : unlock::Report()) ui::Info(l, l.rfind("FAIL", 0) == 0 ? ui::kErr : ui::kText2);
}

// ------------------------------------------------------------------ Saves tab
std::string SlotLabel(const slots::SlotInfo& s) {
  if (!s.used) return "Slot " + std::to_string(s.index + 1) + " \xE2\x80\x94 empty";
  if (!s.error.empty()) return "Slot " + std::to_string(s.index + 1) + " \xE2\x80\x94 unreadable";
  return "Slot " + std::to_string(s.index + 1) + " \xE2\x80\x94 " + s.sum.OneLine();
}

std::atomic<int> g_popupRename{-1}, g_popupImport{-1};
std::atomic<bool> g_popupClose{false};

ImU32 ReportCol(const std::string& l) {
  if (l.rfind("FAIL", 0) == 0) return ui::kErr;
  if (l.rfind("OK", 0) == 0) return ui::kOk;
  if (l.find("version") != std::string::npos || l.rfind("note", 0) == 0) return ui::kWarn;
  return ui::kText2;
}

void TabSave() {
  static bool first = true;
  if (first) {
    slots::Refresh();
    first = false;
  }
  static int lastOp = 0;  // where the result of the last job is shown: 0 under Import, 1 under Export
  unlock::Status st = unlock::CurrentStatus();
  bool busy = slots::Busy() || unlock::Busy();
  int active = slots::ActiveSlot();
  std::vector<slots::SlotInfo> sl = slots::Slots();
  float em = ImGui::GetFontSize();
  auto results = [&](int op) {
    if (lastOp != op) return;
    if (slots::Busy()) ui::Info("working\xE2\x80\xA6", ui::kWarn);
    for (const std::string& l : slots::Report()) ui::Info(l, ReportCol(l));
  };

  // ------------------------------------------------------------------ import
  ui::Group("Import");
  std::vector<slots::ImportEntry> im = slots::Imports();
  bool inMenu = st.state == unlock::State::Ready;
  if (!inMenu)
    ui::Info(std::string("Loading a save works in the main menu after you pick a save slot (now: ") +
             unlock::StateText(st.state) + ").", ui::kWarn);
  static int importAt = -1, renameAt = -1;
  static char newName[96] = {};
  static int sel = 0;
  static bool details = false;
  if (g_popupImport >= 0 && g_popupImport < (int)im.size()) sel = g_popupImport;  // autorun: select it first
  if (g_popupRename >= 0 && g_popupRename < (int)im.size()) sel = g_popupRename;
  if (sel >= (int)im.size()) sel = 0;
  if (im.empty()) ui::Info("Put .dmcpt files into the import folder, then Refresh. Files from friends usually come as .dmcpt.");
  for (int j = 0; j < (int)im.size(); ++j) {
    const slots::ImportEntry& r = im[j];
    RowOpt o;
    o.picked = j == sel;
    o.desc = r.ok ? "A save someone sent you. Click to pick it." + (r.notes.empty() ? "" : "\n" + r.notes)
                  : "Can't load this file: " + r.error;
    if (ui::Plain(("imp" + std::to_string(j)).c_str(), r.name.c_str(), r.ok ? r.sum.Brief() : "can't load",
                  r.ok ? (j == sel ? ui::kWhite : ui::kOff) : ui::kErr, o))
      sel = j;
  }
  const slots::ImportEntry* e = sel < (int)im.size() ? &im[sel] : nullptr;
  {
    std::vector<Btn> b(5);
    b[0].label = "Import\xE2\x80\xA6";
    b[0].kind = BtnKind::Primary;
    b[0].desc = "Asks which slot to overwrite (with a backup), then imports.";
    if (!e) b[0].why = "no save picked";
    else if (!e->ok) b[0].why = "this file can't be loaded";
    else if (busy) b[0].why = "working";
    else if (!inMenu) b[0].why = "main menu with a save slot picked only";
    if (!b[0].why.empty()) b[0].kind = BtnKind::Disabled;
    b[1].label = "Rename";
    b[1].desc = "Rename the save file.";
    if (!e || !e->ok || busy) b[1].kind = BtnKind::Disabled, b[1].why = !e ? "no save picked" : busy ? "working" : "this file can't be loaded";
    b[2].label = details ? "Hide details" : "Details";
    b[2].kind = details ? BtnKind::Primary : BtnKind::Normal;
    b[2].desc = "Time, skills, HP/DT, orbs, keys, versions.";
    b[3].label = "Open import folder";
    b[3].desc = "Put .dmcpt files here.";
    b[4].label = "Refresh";
    b[4].desc = "Read the folder again.";
    if (busy) b[4].kind = BtnKind::Disabled, b[4].why = "working";
    int c = ui::Buttons("impbtns", b);
    bool forceImport = e && g_popupImport == sel && g_popupImport.exchange(-1) == sel;
    bool forceRename = e && g_popupRename == sel && g_popupRename.exchange(-1) == sel;
    if ((c == 0 && b[0].kind != BtnKind::Disabled) || forceImport) {
      importAt = sel;
      lastOp = 0;
      ImGui::OpenPopup("Import save");
    } else if (c == 0) {
      Say("Import: " + b[0].why);
    }
    if ((c == 1 && b[1].kind != BtnKind::Disabled) || forceRename) {
      renameAt = sel;
      lastOp = 0;
      snprintf(newName, sizeof newName, "%s", e->name.c_str());
      ImGui::OpenPopup("Rename save");
    }
    if (c == 2) details = !details;
    if (c == 3) slots::OpenFolder(slots::ImportDir());
    if (c == 4 && b[4].kind != BtnKind::Disabled) slots::Refresh();
  }
  // the result of the last import / rename, right under the buttons
  if (e && e->ok && !e->error.empty()) ui::Info(e->error, ui::kWarn);
  results(0);
  if (e && (details || g_forceDetails)) {
    if (!e->notes.empty()) ui::Info(e->notes, ui::kSoft);
    if (e->ok) {
      ui::Info(e->sum.OneLine(), ui::kSoft);
      for (const std::string& l : savefile::SummaryLines(e->sum)) ui::Info(l);
    }
    ui::Info("File: " + e->display);
    if (!e->exportedAt.empty())
      ui::Info("Exported " + e->exportedAt + " with tool " + e->toolVersion + ", game " + VersionLabel(e->gameVersion) +
               " (" + e->gameVersion + ")");
    if (e->rawSlot >= 0)
      ui::Info("Plain game save files (not a .dmcpt package), Steam account " + std::to_string(e->rawAccount) +
               ". Rename packs them into a .dmcpt file.");
    if (e->ok && e->infoRebuilt) ui::Info("The text on the save slot screen is rebuilt for your game version.");
  }
  if (ImGui::BeginPopupModal("Import save", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
    if (g_popupClose.exchange(false)) ImGui::CloseCurrentPopup();
    static int target = -1;
    int n = slots::NumSlots();
    if (target < 0 || target >= n) target = n > 0 ? n - 1 : 0;
    auto targetLabel = [&](int t) {
      return t < (int)sl.size() ? SlotLabel(sl[t]) + (t == active ? "  (in use now)" : "")
                                : "Slot " + std::to_string(t + 1) + " \xE2\x80\x94 empty";
    };
    std::string nm = importAt >= 0 && importAt < (int)im.size() ? im[importAt].name : "";
    ImGui::Text("Load \"%s\"", nm.c_str());
    ImGui::Text("into");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 30);
    if (ImGui::BeginCombo("##target", targetLabel(target).c_str())) {
      for (int t = 0; t < n; ++t)
        if (ImGui::Selectable(targetLabel(t).c_str(), t == target)) target = t;
      ImGui::EndCombo();
    }
    bool used = target < (int)sl.size() && sl[target].used;
    if (used)
      ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(ui::kWarn), "Slot %d is not empty. What is in it now will be replaced.", target + 1);
    ImGui::TextDisabled("A backup copy of all your saves is made first.");
    UnknownBuildWarning();
    if (ImGui::Button(used ? "Replace and load" : "Load", ImVec2(em * 11, 0))) {
      slots::Import(importAt, target);
      ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(em * 7, 0))) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
  }
  if (ImGui::BeginPopupModal("Rename save", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
    if (g_popupClose.exchange(false)) ImGui::CloseCurrentPopup();
    ImGui::Text("New name:");
    ImGui::SetNextItemWidth(em * 24);
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    bool enter = ImGui::InputText("##newname", newName, sizeof newName, ImGuiInputTextFlags_EnterReturnsTrue);
    if (renameAt >= 0 && renameAt < (int)im.size() && im[renameAt].rawSlot >= 0)
      ImGui::TextDisabled("These are plain save files: they will be packed into a .dmcpt file.");
    ImGui::BeginDisabled(!newName[0]);
    if (ImGui::Button("Rename", ImVec2(em * 7, 0)) || (enter && newName[0])) {
      slots::Rename(renameAt, newName);
      ImGui::CloseCurrentPopup();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(em * 7, 0))) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
  }

  // ------------------------------------------------------------------ export
  ui::Group("Export");
  static int expSlot = -1, nameFor = -2;
  static char name[96] = {};
  static char notes[512] = {};
  static bool saveFirst = true;
  if (expSlot < 0 || expSlot >= (int)sl.size() || !sl[expSlot].used) {
    expSlot = -1;
    for (const auto& s : sl)
      if (s.used && (expSlot < 0 || s.index == active)) expSlot = s.index;
  }
  {
    std::vector<ui::DropItem> items;
    std::vector<int> idx;
    int cur = -1;
    for (const auto& s : sl)
      if (s.used) {
        if (s.index == expSlot) cur = (int)items.size();
        items.push_back({SlotLabel(s) + (s.index == active ? "  (in use now)" : "")});
        idx.push_back(s.index);
      }
    if (items.empty()) items.push_back({"no saves found", ui::kLocked});
    RowOpt o;
    o.desc = "Which of your saves to share.";
    int r = ui::Drop("expslot", "Slot", items, cur < 0 ? 0 : cur, o);
    if (r >= 0 && r < (int)idx.size()) expSlot = idx[r];
  }
  // The name follows the chosen slot until the player types their own.
  if (expSlot >= 0 && expSlot != nameFor) {
    snprintf(name, sizeof name, "%s", sl[expSlot].sum.DefaultName().c_str());
    nameFor = expSlot;
  }
  ui::TextField("expname", "Name", name, sizeof name, "", "File name for the shared save.");
  ui::TextField("expnotes", "Notes", notes, sizeof notes, "Optional",
                "A note for the person you send it to, for example: \"M12 boss, DMD, no Kablooey upgrades\".");
  {
    RowOpt o;
    o.desc = "Saves the slot in use before exporting (main menu), so the file matches what the game shows.";
    if (ui::Toggle("savefirst", "Save the game first", saveFirst, o)) saveFirst = !saveFirst;
  }
  if (expSlot >= 0 && !sl[expSlot].error.empty())
    ui::Info("This slot can't be read: " + sl[expSlot].error, ui::kErr);
  if (st.state == unlock::State::InMission && expSlot == active)
    ui::Info("You are in a mission: the last checkpoint is exported.", ui::kWarn);
  {
    std::vector<Btn> b(2);
    b[0].label = "Export";
    b[0].kind = BtnKind::Primary;
    b[0].desc = "Writes the .dmcpt file to the export folder.";
    if (busy) b[0].why = "working";
    else if (expSlot < 0) b[0].why = "no save to export";
    else if (!name[0]) b[0].why = "type a name first";
    if (!b[0].why.empty()) b[0].kind = BtnKind::Disabled;
    b[1].label = "Open export folder";
    b[1].desc = "Shows the exported files.";
    int c = ui::Buttons("expbtns", b);
    if (c == 0 && b[0].kind != BtnKind::Disabled) {
      lastOp = 1;
      slots::Export(expSlot, name, notes, saveFirst);
    } else if (c == 0) {
      Say("Export: " + b[0].why);
    }
    if (c == 1) slots::OpenFolder(slots::ExportDir());
  }
  results(1);
  g_popupClose = false;  // only for a window that is open now
}

// ------------------------------------------------------------------ Dev tab (developers: plain ImGui widgets)
void TabLog() {
  ImGui::BeginChild("log", ImVec2(0, ImGui::GetFontSize() * 18), ImGuiChildFlags_Borders,
                    ImGuiWindowFlags_HorizontalScrollbar);
  for (const std::string& l : logx::Tail(200)) ImGui::TextUnformatted(l.c_str());
  if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY()) ImGui::SetScrollHereY(1.0f);
  ImGui::EndChild();
}

void TabDev() {
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(P(6), P(4)));
  ImGui::Indent(P(10));
  const VersionInfo& gv = GetGameVersion();
  ImGui::Text("Tool v%s. Game build: %s = %s (TimeDateStamp 0x%08X, SizeOfImage 0x%08X)", kToolVersion, gv.name,
              gv.label, gv.timeDateStamp, gv.sizeOfImage);
  static bool pretend = false;
  if (ImGui::Checkbox("Pretend the game version is unknown (test)", &pretend)) SetPretendUnknown(pretend);
  ImGui::TextWrapped("UE3: %s", ue3::StatusText().c_str());
  ImGui::TextWrapped("Visuals: %s", visuals::DebugLines("").front().c_str());
  {
    static std::string navMsg;
    size_t pts = 0;
    for (const nav::Mission& m : nav::Missions()) pts += m.points.size();
    ImGui::Text("Mission catalog: %s (%zu missions, %zu points)", nav::CatalogSource().c_str(), nav::Missions().size(), pts);
    ImGui::SameLine();
    if (ImGui::SmallButton("Export for editing")) nav::ExportCatalog(&navMsg);
    if (!navMsg.empty()) ImGui::TextDisabled("%s", navMsg.c_str());
  }
  bool busy = dumper::Busy();
  ImGui::BeginDisabled(busy);
  if (ImGui::Button("Dump Names")) dumper::RunAsync(dumper::Kind::Names);
  ImGui::SameLine();
  if (ImGui::Button("Dump Objects")) dumper::RunAsync(dumper::Kind::Objects);
  ImGui::SameLine();
  if (ImGui::Button("Dump Classes")) dumper::RunAsync(dumper::Kind::Classes);
  ImGui::SameLine();
  if (ImGui::Button("Dump Profile (live)")) dumper::RunAsync(dumper::Kind::Profile);
  if (ImGui::Button("Layout + signatures")) dumper::RunAsync(dumper::Kind::Layout);
  ImGui::SameLine();
  if (ImGui::Button("Rescan UE3")) {
    ue3::Reset();
    dumper::RunAsync(dumper::Kind::Layout);
  }
  ImGui::SameLine();
  if (ImGui::Button("Dump Scripts")) dumper::RunAsync(dumper::Kind::Scripts);
  ImGui::EndDisabled();
  ImGui::SetNextItemWidth(P(200));
  ImGui::SliderInt("Array element limit", &g_cfg.dumpArrayLimit, 16, 4096);
  ImGui::TextWrapped("%s%s", busy ? "[working] " : "", dumper::LastResult().c_str());
  ImGui::TextDisabled("Output: Binaries\\Win32\\DmCPT_dumps\\");
  if (ue3::Ready() && ImGui::CollapsingHeader("Layout")) ImGui::TextUnformatted(ue3::LayoutReport().c_str());
  savestate::DevUi();

  ImGui::Separator();
  ImGui::Text("ProcessEvent hook: %s   game-thread queue: %zu   Steam guard blocked: %d%s",
              engine::Hooked() ? "on" : "OFF", engine::Pending(), steam::BlockedCount(),
              steam::Blocking() ? "  [BLOCKING]" : "");
  static char filter[512] = {};
  static bool filterInit = false;
  if (!filterInit) {
    snprintf(filter, sizeof filter, "%s", g_cfg.peLogFilter.c_str());
    filterInit = true;
  }
  bool changed = ImGui::Checkbox("Log ProcessEvent calls", &g_cfg.peLog);
  ImGui::SameLine();
  ImGui::SetNextItemWidth(-P(10));
  changed |= ImGui::InputText("##pefilter", filter, sizeof filter);
  if (changed) {
    g_cfg.peLogFilter = filter;
    engine::SetPeLog(g_cfg.peLog, g_cfg.peLogFilter);
  }
  ImGui::BeginDisabled(unlock::Busy());
  if (ImGui::Button("Test calls (read-only)")) unlock::RunTestCalls();
  ImGui::EndDisabled();
  ImGui::SameLine();
  if (ImGui::Button("Backup saves now")) {
    std::string err;
    std::wstring dst = steam::BackupSaves("manual", &err);
    LOG("menu: backup %s", dst.empty() ? ("FAILED: " + err).c_str() : util::WideToUtf8(dst).c_str());
  }
  for (const std::string& l : unlock::Report()) ImGui::TextWrapped("%s", l.c_str());

  ImGui::SeparatorText("Features");
  ImGui::TextUnformatted(features::DebugText().c_str());
  if (ImGui::CollapsingHeader("Hooks (applied after game restart)")) {
    ImGui::Checkbox("D3D9 hook (menu + overlay)", &g_cfg.hookD3D9);
    ImGui::Text("Draw in:");
    for (const char* m : {"vtable", "present", "endscene"}) {
      ImGui::SameLine();
      if (ImGui::RadioButton(m, g_cfg.renderHook == m)) g_cfg.renderHook = m;
    }
    ImGui::Checkbox("WndProc hook (menu mouse/keyboard)", &g_cfg.hookWndProc);
    ImGui::Checkbox("Mute DirectInput while menu open", &g_cfg.hookDInput);
    ImGui::Checkbox("Mute gamepad (XInput) while menu open", &g_cfg.hookXInput);
    ImGui::Checkbox("Free the cursor while menu open", &g_cfg.hookCursor);
    ImGui::Checkbox("Open menu at start", &g_cfg.debugMenuOpenAtStart);
    if (ImGui::Button("Save hooks to config")) SaveConfig();
  }
  if (ImGui::CollapsingHeader("Log", ImGuiTreeNodeFlags_DefaultOpen)) TabLog();
  ImGui::Unindent(P(10));
  ImGui::PopStyleVar();
}

// ------------------------------------------------------------------ enemy health
// "450 / 600" above each enemy (Barlow Condensed ExtraBold, white with a black outline) and a small bar,
// projected with the camera of the last game frame (UE3 view: X forward, Y right, Z up; FOV is horizontal).
void DrawEnemyHp() {
  enemies::HpView v = enemies::HpLabels();
  if (!v.valid || v.labels.empty()) return;
  ImVec2 ds = ImGui::GetIO().DisplaySize;
  const float k = 6.2831853f / 65536.0f;
  float p = v.pitch * k, y = v.yaw * k;
  float fx = std::cos(p) * std::cos(y), fy = std::cos(p) * std::sin(y), fz = std::sin(p);
  float rx = -std::sin(y), ry = std::cos(y);
  float ux = -std::sin(p) * std::cos(y), uy = -std::sin(p) * std::sin(y), uz = std::cos(p);
  float fov = (v.fov > 5 && v.fov < 170 ? v.fov : 90.0f) * 3.14159265f / 180.0f;
  float cx = ds.x * 0.5f, cy = ds.y * 0.5f, focal = cx / std::tan(fov * 0.5f);
  ImDrawList* dl = ImGui::GetBackgroundDrawList();  // under the menu and the damage log
  float s = ui::Screen();
  float big = 22 * s, smallPx = 15 * s, o = std::max(1.0f, std::round(2 * s));
  ImFont* fb = ui::Get(ui::F::Heavy, big);
  ImFont* fs = ui::Get(ui::F::Heavy, smallPx);
  big = ui::FontScale(fb, big) * fb->FontSize;  // the sizes the fonts were built for
  smallPx = ui::FontScale(fs, smallPx) * fs->FontSize;
  for (const enemies::HpLabel& l : v.labels) {
    float dx = l.x - v.camX, dy = l.y - v.camY, dz = l.z - v.camZ;
    float depth = dx * fx + dy * fy + dz * fz;
    if (depth < 50) continue;  // behind the camera
    float sx = cx + (dx * rx + dy * ry) * focal / depth, sy = cy - (dx * ux + dy * uy + dz * uz) * focal / depth;
    if (sx < -100 || sx > ds.x + 100 || sy < -50 || sy > ds.y + 50) continue;
    char a[24], b[24];
    snprintf(a, sizeof a, "%.0f", l.hp);
    snprintf(b, sizeof b, " / %.0f", l.maxHp);
    ImVec2 sa = fb->CalcTextSizeA(big, FLT_MAX, 0, a), sb = fs->CalcTextSizeA(smallPx, FLT_MAX, 0, b);
    float barW = 80 * s, barH = std::max(3.0f, std::round(5 * s)), gap = 3 * s;
    float total = sa.x + sb.x;
    float bottom = std::floor(sy - 4 * s);
    ImVec2 bar0(std::floor(sx - barW * 0.5f), bottom - barH), bar1(bar0.x + barW, bottom);
    ImVec2 ta(std::floor(sx - total * 0.5f), std::floor(bar0.y - gap - sa.y));
    ImVec2 tb(std::floor(ta.x + sa.x), std::floor(ta.y + sa.y - sb.y - big * 0.06f));
    for (int ox = -1; ox <= 1; ++ox)
      for (int oy = -1; oy <= 1; ++oy)
        if (ox || oy) {
          dl->AddText(fb, big, ImVec2(ta.x + ox * o, ta.y + oy * o), IM_COL32(0, 0, 0, 255), a);
          dl->AddText(fs, smallPx, ImVec2(tb.x + ox * o, tb.y + oy * o), IM_COL32(0, 0, 0, 255), b);
        }
    dl->AddText(fb, big, ta, IM_COL32(255, 255, 255, 255), a);
    dl->AddText(fs, smallPx, tb, IM_COL32(0xD6, 0xD3, 0xCF, 255), b);
    float f = l.maxHp > 0 ? std::min(1.0f, std::max(0.0f, l.hp / l.maxHp)) : 0;
    dl->AddRectFilled(ImVec2(bar0.x - 1, bar0.y - 1), ImVec2(bar1.x + 1, bar1.y + 1), IM_COL32(0, 0, 0, 255));
    dl->AddRectFilled(bar0, bar1, IM_COL32(0, 0, 0, 205));
    if (f > 0)
      dl->AddRectFilled(bar0, ImVec2(bar0.x + barW * f, bar1.y), f < 0.25f ? ui::kLowHp : IM_COL32(0xF2, 0xF0, 0xED, 255));
  }
}

// ------------------------------------------------------------------ the window
float g_styleFor = -1;

void Header(const ImVec2& wp, float W, std::string& tab) {
  ImDrawList* dl = ImGui::GetWindowDrawList();
  float h = P(24);
  float tpx = P(13);
  ui::Text(dl, ui::F::Title, tpx, ImVec2(wp.x + P(10), wp.y + (h - tpx) * 0.5f), ui::kText, "PRACTICE TOOL", tpx * 0.14f);
  float tw = ui::Measure(ui::F::Title, tpx, "PRACTICE TOOL", tpx * 0.14f).x;
  float vpx = P(10);
  std::string ver = std::string("v") + kToolVersion;
  ui::Text(dl, ui::F::Mono, vpx, ImVec2(wp.x + P(10) + tw + P(8), wp.y + (h - vpx) * 0.5f + P(1)), ui::kOff, ver.c_str());
  float leftEnd = wp.x + P(10) + tw + P(8) + ui::Measure(ui::F::Mono, vpx, ver.c_str()).x;
  // UPDATE! right after the version (#38): only when GitHub has a newer one, never in Speedrun mode
  updater::View up = updater::Get();
  if (up.state != updater::State::None && !features::SpeedrunMode()) {
    std::string l = "UPDATE!", d;
    if (up.state == updater::State::Downloading) {
      l = "UPDATE " + std::to_string(up.percent) + "%";
      d = "Downloading v" + up.version + " from GitHub.";
    } else if (up.state == updater::State::Done) {
      l = "RESTART";
      d = "v" + up.version + " is ready. Restart the game to finish.";
    } else {
      d = "v" + up.version + " is out. Click to download it from GitHub; restart the game to finish.";
      if (!up.error.empty()) d += "\nThe last try did not work: " + up.error + ". Nothing was changed.";
    }
    float ux = leftEnd + P(8);
    if (ui::Tag("##update", l.c_str(), up.state == updater::State::Downloading, ux, wp.y + h * 0.5f + P(1), d)) updater::Click();
    leftEnd = ux + ui::TagWidth(l.c_str());
  }
  // from the right end: close (x), the game version, the SPEEDRUN switch (#35)
  ImVec2 x0(wp.x + W - P(4) - P(22), wp.y + P(1));
  ImGui::SetCursorScreenPos(x0);
  bool close = ImGui::InvisibleButton("##close", ImVec2(P(22), P(22)));
  bool xh = ImGui::IsItemHovered();
  if (xh) dl->AddRectFilled(x0, ImVec2(x0.x + P(22), x0.y + P(22)), ui::Accent());
  float xpx = P(14);
  ImVec2 xs = ui::Measure(ui::F::Mono, xpx, "\xC3\x97");
  ui::Text(dl, ui::F::Mono, xpx, ImVec2(x0.x + (P(22) - xs.x) * 0.5f, x0.y + (P(22) - xpx) * 0.5f),
           xh ? ui::kWhite : IM_COL32(0x9A, 0x9A, 0x9A, 255), "\xC3\x97");
  if (xh) ui::SetHint("Closes the menu (same as the menu key).");
  if (close) {
    state::menuOpen = false;
    LOG("menu closed (x)");
  }
  ImU32 gc;
  std::string gv = GameVersionText(&gc);
  {  // the switch always fits: a long version text ("... undetected (still can use tool)") gives way
    float room = x0.x - P(6) - P(12) - P(12) - ui::PillWidth("SPEEDRUN") - P(12) - leftEnd;
    size_t br = gv.find(" (");
    if (br != std::string::npos && ui::Measure(ui::F::Mono, vpx, gv.c_str()).x > room) gv.resize(br);
    gv = ui::Ellipsize(ui::F::Mono, vpx, gv, std::max(room, P(20)));
  }
  ImVec2 gs = ui::Measure(ui::F::Mono, vpx, gv.c_str());
  float gx = x0.x - P(6) - gs.x;
  float gy = wp.y + (h - vpx) * 0.5f + P(1);
  ui::Text(dl, ui::F::Mono, vpx, ImVec2(gx, gy), gc, gv.c_str());
  dl->AddRectFilled(ImVec2(gx - P(12), gy + vpx * 0.5f - P(3)), ImVec2(gx - P(6), gy + vpx * 0.5f + P(3)), gc);
  if (ImGui::IsMouseHoveringRect(ImVec2(gx - P(12), wp.y), ImVec2(gx + gs.x, wp.y + h)))
    ui::SetHint(GameVersionKnown() ? "The tool knows your game version: everything is made for it."
                                   : "The tool does not know your game version. Nothing is locked, but some things may "
                                     "not work: Settings > Compatibility report helps us add it.");
  if (ui::Pill("##speedrun", "SPEEDRUN", features::SpeedrunMode(), gx - P(12) - P(12), wp.y + h * 0.5f + P(1),
               std::string(features::SpeedrunMode() ? "Speedrun mode is ON. " : "Speedrun mode is off. ") + kSpeedrunHelp))
    SwitchSpeedrun();

  // tabs
  float ty = wp.y + h + P(4), tabH = P(4) * 2 + tpx * 1.2f;
  float x = wp.x + P(4);
  int n = g_cfg.showDevTab ? kTabCount : kTabCount - 1;
  // #29: 10-11 tabs: less padding when they do not fit in one line, then a second line
  // laid out for a narrow tab's window on every tab: the names stay where they are when the width changes
  float sp = tpx * 0.06f, pad = P(16), avail = std::min(W, P(kNarrowW)) - P(8), sum = 0;
  for (int i = 0; i < n; ++i) sum += ui::Measure(ui::F::Title, tpx, ui::Upper(kTabs[i]).c_str(), sp).x;
  if (sum + pad * n > avail) pad = std::max(P(8), (avail - sum) / n);
  for (int i = 0; i < n; ++i) {
    std::string t = ui::Upper(kTabs[i]);
    float w = ui::Measure(ui::F::Title, tpx, t.c_str(), sp).x + pad;
    if (x + w > wp.x + P(4) + avail + 0.5f && x > wp.x + P(4)) {  // wrap
      x = wp.x + P(4);
      ty += tabH;
    }
    ImVec2 a(x, ty);
    ImGui::SetCursorScreenPos(a);
    ImGui::PushID(i);
    bool hit = ImGui::InvisibleButton("##tab", ImVec2(w, tabH));
    bool hv = ImGui::IsItemHovered();
    ImGui::PopID();
    bool on = tab == kTabs[i];
    if (on) dl->AddRectFilled(a, ImVec2(a.x + w, a.y + tabH), ui::Accent());
    ui::Text(dl, ui::F::Title, tpx, ImVec2(a.x + pad * 0.5f, a.y + P(4)), on || hv ? ui::kWhite : ui::kTabIdle, t.c_str(), sp);
    if (hit && !on) {
      tab = kTabs[i];
      ui::ClearHint();
      g_editOpen = g_shareOpen = false;
      if (hotkeys::Capturing() && hotkeys::CaptureTarget() != &g_cfg.menuKey) hotkeys::CancelCapture();
    }
    x += w;
  }
  float ly = ty + tabH;
  dl->AddRectFilled(ImVec2(wp.x, ly), ImVec2(wp.x + W, ly + std::max(1.0f, std::round(P(2)))), ui::Accent());

  // status: where the player is | the last message (fades after 5 s)
  float sy = ly + P(2), spx = P(11);
  nav::Snapshot ns = nav::Now();
  std::string left;
  if (ns.mission && ns.missionIndex >= 0) {
    left = "In mission: " + ShortMission(nav::Missions()[ns.missionIndex].name);
    if (ns.difficulty >= 0 && !nav::Missions()[ns.missionIndex].secret) left += std::string(" \xC2\xB7 ") + nav::DifficultyName(ns.difficulty);
  } else if (ns.mission && ns.devRoom >= 0) {
    left = std::string("In: ") + nav::DevRooms()[ns.devRoom].name;
    if (ns.difficulty >= 0) left += std::string(" \xC2\xB7 ") + nav::DifficultyName(ns.difficulty);
  } else if (ns.mission) {
    left = "In a level: " + ns.map;
  } else if (ns.frontEnd) {
    left = "Main menu";
  } else {
    left = ns.ready ? "Loading\xE2\x80\xA6" : "Starting up\xE2\x80\xA6";
  }
  {
    auto lk = features::Lock();
    std::string act;
    for (const auto& p : features::D().presets)
      if (p.active) act += (act.empty() ? "" : ", ") + p.name;
    if (!act.empty()) left += " \xC2\xB7 preset: " + act;
  }
  std::string toast;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_toast.empty() && GetTickCount64() - g_toastAt < 5000) toast = g_toast;
  }
  float sh = P(3) * 2 + spx * 1.3f;
  float tw2 = toast.empty() ? 0 : ui::Measure(ui::F::Mono, spx, toast.c_str()).x;
  float maxToast = W * 0.62f;
  std::string ts = ui::Ellipsize(ui::F::Mono, spx, toast, maxToast);
  tw2 = std::min(tw2, maxToast);
  ui::Text(dl, ui::F::Mono, spx, ImVec2(wp.x + P(10), sy + P(3)), IM_COL32(0x9A, 0x9A, 0x9A, 255),
           ui::Ellipsize(ui::F::Mono, spx, left, W - P(30) - tw2).c_str());
  if (!ts.empty()) ui::Text(dl, ui::F::Mono, spx, ImVec2(wp.x + W - P(10) - tw2, sy + P(3)), ui::MessageCol(), ts.c_str());
  dl->AddRectFilled(ImVec2(wp.x, sy + sh), ImVec2(wp.x + W, sy + sh + std::max(1.0f, std::round(P(1)))),
                    IM_COL32(0x22, 0x22, 0x22, 255));
  ImGui::SetCursorScreenPos(ImVec2(wp.x, sy + sh + std::max(1.0f, std::round(P(1)))));
}

// The hint box at the bottom: lines of the description, wrapped, 1.55 line height. Always kHintLines high, so
// the list above never changes size when the mouse moves (user: the last row jumped away from under the cursor);
// a longer text is cut, its last line ends with "...". Returns its height.
constexpr int kHintLines = 4;
float HintHeight(const std::string& text, float W, std::vector<std::string>* lines, int maxLines) {
  float px = P(12), lh = px * 1.55f, wrap = W - P(20);
  ImFont* f = ui::Get(ui::F::Mono, px);
  float sc = std::fabs(px - f->FontSize) <= 0.75f ? 1.0f : px / f->FontSize;  // as ui::Text draws it
  int n = 0;
  size_t s = 0;
  while (s <= text.size()) {
    size_t e = text.find('\n', s);
    if (e == std::string::npos) e = text.size();
    const char* b = text.c_str() + s;
    const char* end = text.c_str() + e;
    if (b == end) {
      ++n;
      if (lines) lines->push_back("");
    }
    while (b < end) {
      const char* w = f->CalcWordWrapPositionA(sc, b, end, wrap);
      if (w == b) w = b + 1;
      if (lines) lines->push_back(std::string(b, w));
      ++n;
      b = w;
      while (b < end && *b == ' ') ++b;
    }
    s = e + 1;
  }
  if (lines && (int)lines->size() > maxLines) {
    lines->resize(maxLines);
    std::string& last = lines->back();
    while (!last.empty() && (last.back() == ' ' || last.back() == '.')) last.pop_back();
    std::string dotted = last + "\xE2\x80\xA6";
    last = ui::Ellipsize(ui::F::Mono, px, dotted, wrap);  // fits: dotted itself, else cut with the dots
  }
  (void)n;
  return P(7) * 2 + maxLines * lh;
}

void Window() {
  ImGuiIO& io = ImGui::GetIO();
  ImVec2 ds = io.DisplaySize;
  if (ds.x <= 0 || ds.y <= 0) return;
  float base = ScreenBase(ds);
  std::string tab;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    tab = g_tab;
  }
  if (tab == "Dev" && !g_cfg.showDevTab) tab = "Settings";
  // The size is worked out every frame from the saved zoom and the height the tab needed last time (css px of the text).
  // Only while the mouse button is down the window is the player's; what they did is taken over when they let go.
  static std::map<std::string, float> fit;
  static ImVec2 setPos, setSize;             // what we asked for
  static bool moved = false, sized = false;  // the player dragged the window / an edge
  static bool cut = false;                   // the tab needs more height than it gets: it scrolls
  static ImVec2 userPos, userSize;
  float zoom = SavedZoom(ds);
  auto save = [&] {
    if (g_cfg.winW <= 0) g_cfg.winW = zoom * kNarrowW * base / ds.x;
    if (g_cfg.winH <= 0) g_cfg.winH = std::min(1.0f, kBaseH * base / ds.y);
    MarkConfigDirty();
  };
  if (g_winSet[2] > 0) {  // autorun ui_win: as if dragged on this tab; the height is the limit of every tab
    ZoomFromWidth(tab, g_winSet[2] * ds.x / base, zoom, &zoom, &g_cfg.winWide);
    g_cfg.winW = zoom * kNarrowW * base / ds.x;
    g_cfg.winX = g_winSet[0];
    g_cfg.winY = g_winSet[1];
    g_cfg.winH = g_winSet[3];
    g_cfg.winTabH.clear();
    g_winSet[2] = -1;
    save();
  }
  bool down = ImGui::IsMouseDown(ImGuiMouseButton_Left);
  if (!down && (moved || sized)) {
    if (moved || g_cfg.winW <= 0) {
      g_cfg.winX = std::max(0.0f, userPos.x / ds.x);
      g_cfg.winY = std::max(0.0f, userPos.y / ds.y);
    }
    save();
    if (sized && std::fabs(userSize.x - setSize.x) > 1.0f) {
      ZoomFromWidth(tab, userSize.x / base, zoom, &zoom, &g_cfg.winWide);
      g_cfg.winW = zoom * kNarrowW * base / ds.x;
    }
    if (sized && std::fabs(userSize.y - setSize.y) > 1.0f) {
      // lower than the tab needs (or a tab that scrolls anyway): this tab's own height from now on. About as high or
      // higher: the window goes on fitting the tab.
      float need = fit[tab] * base * zoom;
      bool fits = userSize.y >= need * (cut ? 1.0f : 0.85f) && need <= g_cfg.winH * ds.y;
      if (!fits) g_cfg.winTabH[tab] = std::min(1.0f, userSize.y / ds.y);
      else g_cfg.winTabH.erase(tab);
    }
    moved = sized = false;
    g_dragZoom = 0;
  }
  if (!down || setSize.x <= 0) {
    float wide = g_cfg.winWide > 0 ? std::max(kNarrowW, std::min(kWideW, g_cfg.winWide)) : kWideW;
    float limit = g_cfg.winH > 0 ? g_cfg.winH * ds.y : kBaseH * base;
    auto own = g_cfg.winTabH.find(tab);
    if (own != g_cfg.winTabH.end()) limit = own->second * ds.y;
    limit = std::max(std::min(220 * base, ds.y), std::min(limit, ds.y));
    auto f = fit.find(tab);
    float need = f != fit.end() ? std::ceil(f->second * base * zoom) : setSize.y > 0 ? setSize.y : limit;
    cut = need > limit;
    setSize = ImVec2(std::floor(std::min((WideTab(tab) ? wide : kNarrowW) * base * zoom, ds.x * 0.96f)),
                     std::floor(std::max(std::min(220 * base, ds.y), std::min(limit, need))));
    // the whole window stays on screen; the place the player chose is kept for the tabs that fit there
    ImVec2 at = g_cfg.winW > 0 ? ImVec2(g_cfg.winX * ds.x, g_cfg.winY * ds.y) : ImVec2(60 * base, 60 * base);
    setPos = ImVec2(std::floor(std::max(0.0f, std::min(at.x, ds.x - setSize.x))),
                    std::floor(std::max(0.0f, std::min(at.y, ds.y - setSize.y))));
    ImGui::SetNextWindowSize(setSize, ImGuiCond_Always);
    ImGui::SetNextWindowPos(setPos, ImGuiCond_Always);
  }
  ImGui::SetNextWindowSizeConstraints(ImVec2(std::min(kNarrowW * kZoomMin * base, ds.x), std::min(220 * base, ds.y)), ds);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
  ImGui::PushStyleColor(ImGuiCol_WindowBg, ui::kWindowBg);
  bool vis = ImGui::Begin("##DmCPracticeTool", nullptr,
                          ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar |
                              ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings);
  ImGui::PopStyleColor();
  if (vis) {
    ImFont* font = ImGui::GetFont();
    ImGui::SetWindowFontScale(ui::FontScale(font, P(13)));
    ImVec2 np = ImGui::GetWindowPos(), sz = ImGui::GetWindowSize();
    g_winRect[0] = (int)np.x, g_winRect[1] = (int)np.y, g_winRect[2] = (int)sz.x, g_winRect[3] = (int)sz.y;
    if (down) {
      if (std::fabs(sz.x - setSize.x) > 1.0f || std::fabs(sz.y - setSize.y) > 1.0f) sized = true;
      if (std::fabs(np.x - setPos.x) > 1.0f || std::fabs(np.y - setPos.y) > 1.0f) moved = true;
      userPos = np;
      userSize = sz;
      if (sized) {
        float wide = g_cfg.winWide;
        g_dragZoom = zoom;
        if (std::fabs(sz.x - setSize.x) > 1.0f) ZoomFromWidth(tab, sz.x / base, zoom, &g_dragZoom, &wide);
      }
    }
    // soft shadow under the window
    ImDrawList* bg = ImGui::GetBackgroundDrawList();
    for (int i = 1; i <= 8; ++i) {
      float e = P(4.0f * i);
      bg->AddRectFilled(ImVec2(np.x - e * 0.5f, np.y - e * 0.25f + P(10)), ImVec2(np.x + sz.x + e * 0.5f, np.y + sz.y + e * 0.5f + P(10)),
                        IM_COL32(0, 0, 0, 14));
    }
    ComputeConflicts();
    static std::string hintTab;  // the hint belongs to the tab it was set on (also when a script switches tabs)
    if (hintTab != tab) {
      ui::ClearHint();
      hintTab = tab;
    }
    const std::string drawn = tab;
    Header(np, sz.x, tab);
    std::vector<std::string> lines;
    const std::string& hint = ui::Hint();
    std::string shown = hint.empty() ? "Point at a line to see what it does." : hint;
    float hintH = g_cfg.hideHints ? 0 : HintHeight(shown, sz.x, &lines);
    float listTop = ImGui::GetCursorScreenPos().y;
    float listH = std::max(P(40), np.y + sz.y - listTop - hintH);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, std::max(3.0f, P(6)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, P(2)));
    ImGui::BeginChild("##list", ImVec2(sz.x, listH), ImGuiChildFlags_AlwaysUseWindowPadding, 0);
    ImGui::PopStyleVar(2);
    g_drawTab = tab;
    g_seen[tab].clear();
    if (tab == "Cheats") TabCheats();
    else if (tab == "Practice") TabPractice();
    else if (tab == "Enemies") TabEnemies();
    else if (tab == "Visuals") TabVisuals();
    else if (tab == "Runs") TabRuns();
    else if (tab == "Save states") TabSaveStates();
    else if (tab == "Unlocks") TabUnlocks();
    else if (tab == "Saves") TabSave();
    else if (tab == "Hotkeys") TabHotkeys();
    else if (tab == "Settings") TabSettings();
    else if (tab == "Dev") TabDev();
    g_drawTab.clear();
    ui::Space(6);
    // what this tab needs without scrolling: everything above the list, the list, the hint
    fit[tab] = (listTop - np.y + ImGui::GetCursorPosY() + P(2) + hintH + 1.0f) / ui::S();
    ImGui::EndChild();
    if (!g_cfg.hideHints) {
      ImDrawList* dl = ImGui::GetWindowDrawList();
      float y = np.y + sz.y - hintH;
      dl->AddRectFilled(ImVec2(np.x, y), ImVec2(np.x + sz.x, y + std::max(1.0f, std::round(P(1)))), IM_COL32(0x2A, 0x2A, 0x2A, 255));
      float px = P(12), lh = px * 1.55f;
      for (size_t i = 0; i < lines.size(); ++i)
        ui::Text(dl, ui::F::Mono, px, ImVec2(np.x + P(10), y + P(7) + i * lh + (lh - px) * 0.5f),
                 hint.empty() ? ui::kOff : ui::kSoft, lines[i].c_str());
    }
    if (tab != drawn) {  // clicked in the header (a script may have picked another one meanwhile)
      std::lock_guard<std::mutex> lk(g_mu);
      g_tab = tab;
    }
  }
  ImGui::End();
  ImGui::PopStyleVar(3);
}

}  // namespace

void Toast(const std::string& s) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_toast = s;
  g_toastAt = GetTickCount64();
}

int LabelState() { return g_labelState; }
unsigned DrawnFrames() { return g_drawnFrames; }

void Notice(const std::string& text, bool ok) {
  std::lock_guard<std::mutex> lk(g_noticeMu);
  g_notice = text;
  g_noticeOk = ok;
  g_noticeAt = GetTickCount64();
}

void ForceDetails(bool open) { g_forceDetails = open; }
void OpenSavePopup(const std::string& which, int index) {
  if (which == "rename") g_popupRename = index;
  if (which == "import") g_popupImport = index;
  if (which == "close") g_popupClose = true;
}

void SelectTab(const std::string& name) {
  std::lock_guard<std::mutex> lk(g_mu);
  for (const char* t : kTabs)
    if (_stricmp(t, name.c_str()) == 0 || (_stricmp(name.c_str(), "save") == 0 && !strcmp(t, "Saves")) ||
        (_stricmp(name.c_str(), "timers") == 0 && !strcmp(t, "Runs")) ||  // the tab's name up to #16
        (_stricmp(name.c_str(), "savestates") == 0 && !strcmp(t, "Save states")))  // autorun: one word
      g_tab = t;
}

void SetWindow(float x, float y, float w, float h) {
  g_winSet[0] = x;
  g_winSet[1] = y;
  g_winSet[3] = h;
  g_winSet[2] = w;
}

void WindowRect(int out[4]) {
  for (int i = 0; i < 4; ++i) out[i] = g_winRect[i];
}

void SetupStyle() { ui::ApplyImGuiStyle(1.0f); }

void SetBindsWindow(int open) {
  if (open >= 0) {
    g_cfg.bindsOpen = open != 0;
    MarkConfigDirty();
  }
}
void PlaceBindsWindow(float x, float y, float w, float h) {
  g_bindsSet[0] = x;
  g_bindsSet[1] = y;
  g_bindsSet[3] = h;
  g_bindsSet[2] = w;
}
int BindsWindowColumns() { return g_bindsCols; }
void CheckBindsLayout() { g_checkLayout = true; }

void Draw() {
  ImGuiIO& io = ImGui::GetIO();
  ImVec2 ds = io.DisplaySize;
  float ss = std::min(3.0f, std::max(0.6f, ds.y / 1080.0f));
  float base = ss * ui::kBoost;  // zoom 1 (user: the prototype sizes were too small to read)
  float zoom = state::menuOpen && g_dragZoom > 0 ? g_dragZoom : SavedZoom(ds);
  ui::SetScales(ss, base * zoom);
  if (ui::SetTheme(g_cfg.uiColour) || std::fabs(g_styleFor - ui::S()) > 0.01f) {
    g_styleFor = ui::S();
    ui::ApplyImGuiStyle(ui::S());
  }
  DrawOverlay();
  ConfigAutosaveTick();
  ImFont* font = ui::Get(ui::F::Mono, 13 * ui::S());
  ImGui::PushFont(font);
  visuals::Draw();  // wireframes first: the health numbers stay readable on top
  DrawEnemyHp();
  damagelog::Draw(state::menuOpen);
  timers::Draw(state::menuOpen);
  inputdisp::Draw(state::menuOpen);
  tricktiming::Draw(state::menuOpen);
  evadetiming::Draw(state::menuOpen);
  if (state::menuOpen) Window();
  else DrawNotice();  // #29 (with the menu open the status line shows the same text)
  if (state::menuOpen && g_cfg.bindsOpen) BindsWindow();  // closes with the menu, opens again with it
  if (g_checkLayout.exchange(false)) CheckBindLayout();
  ImGui::PopFont();
}

}  // namespace menu
