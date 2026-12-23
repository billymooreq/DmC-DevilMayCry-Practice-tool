#pragma once
#include <string>
#include <vector>

#include "imgui.h"

// The look of the tool (v0.11 "list like a debug menu"): palette, fonts built into the DLL, scale, and the row
// widgets every tab is made of. Render thread only. Rules: ui_guidelines.md.
namespace ui {

// ---- accent colours: Settings > "Interface colour" (#35). The ONE place they are kept: everything drawn in the tool's
// own colour asks Accent() & co. every frame, so a new element follows the setting by itself. Colours that mean
// something (errors, key conflicts, good / warning, the shapes in Visuals, "Practice Tool Active") are the constants
// below and never change. Render thread only.
struct Theme {
  const char* name;  // in the menu
  const char* key;   // in the config
  ImU32 accent;      // active tab, hover, headings, sliders, lines, frames (white text on it: contrast >= 4.5)
  ImU32 heading;     // group headings: small text on the dark window (blue is lighter here: contrast 7)
  ImU32 accentHi;    // a big button under the mouse
  ImU32 accentDown;  // ImGui's own buttons while pressed
  ImU32 sel;         // picked item, dropdown hover
  ImU32 message;     // message in the status line, "press..." in a key box
};
constexpr Theme kThemes[] = {
    {"Red", "red", IM_COL32(0xD7, 0x14, 0x1A, 255), IM_COL32(0xD7, 0x14, 0x1A, 255), IM_COL32(0xEE, 0x22, 0x28, 255),
     IM_COL32(0xA8, 0x10, 0x14, 255), IM_COL32(0x3A, 0x0D, 0x10, 255), IM_COL32(0xFF, 0x6B, 0x70, 255)},
    {"Blue", "blue", IM_COL32(0x1E, 0x74, 0xDC, 255), IM_COL32(0x4D, 0x9D, 0xFF, 255), IM_COL32(0x2F, 0x8B, 0xF2, 255),
     IM_COL32(0x12, 0x54, 0x9E, 255), IM_COL32(0x0C, 0x24, 0x44, 255), IM_COL32(0x74, 0xB2, 0xFF, 255)},
};
constexpr int kThemeCount = (int)(sizeof kThemes / sizeof kThemes[0]);
int ThemeFromKey(const std::string& key);  // unknown = 0 (red)
bool SetTheme(int index);                  // render thread, every frame; true = it changed (restyle ImGui)
const Theme& CurTheme();
inline ImU32 Accent() { return CurTheme().accent; }
inline ImU32 Heading() { return CurTheme().heading; }
inline ImU32 AccentHi() { return CurTheme().accentHi; }
inline ImU32 AccentDown() { return CurTheme().accentDown; }
inline ImU32 SelBg() { return CurTheme().sel; }
inline ImU32 MessageCol() { return CurTheme().message; }
inline ImU32 WithAlpha(ImU32 c, int a) { return (c & ~IM_COL32_A_MASK) | ((ImU32)a << IM_COL32_A_SHIFT); }

// ---- palette (the same in every theme)
constexpr ImU32 kLowHp = IM_COL32(0xD7, 0x14, 0x1A, 255);      // an enemy's health bar under 25%
constexpr ImU32 kOn = IM_COL32(0x2F, 0xB8, 0x5F, 255);         // the SPEEDRUN switch while it is on
constexpr ImU32 kOnHi = IM_COL32(0x45, 0xD6, 0x78, 255);       // ... under the mouse
constexpr ImU32 kOnText = IM_COL32(0x06, 0x16, 0x0C, 255);
constexpr ImU32 kText = IM_COL32(0xEC, 0xEC, 0xEC, 255);
constexpr ImU32 kText2 = IM_COL32(0x8A, 0x8A, 0x8A, 255);      // secondary text
constexpr ImU32 kOff = IM_COL32(0x7A, 0x7A, 0x7A, 255);        // [off]
constexpr ImU32 kLocked = IM_COL32(0x5F, 0x5F, 0x5F, 255);     // locked / unavailable
constexpr ImU32 kErr = IM_COL32(0xFF, 0x5A, 0x5F, 255);        // "... has priority", errors
constexpr ImU32 kOk = IM_COL32(0x5F, 0xD3, 0x8A, 255);
constexpr ImU32 kWarn = IM_COL32(0xF2, 0xC1, 0x4E, 255);
constexpr ImU32 kFieldBg = IM_COL32(0x1A, 0x1A, 0x1A, 255);
constexpr ImU32 kFieldBorder = IM_COL32(0x3A, 0x3A, 0x3A, 255);
constexpr ImU32 kBtnBg = IM_COL32(0x1C, 0x1C, 0x1C, 255);
constexpr ImU32 kBtnBorder = IM_COL32(0x2E, 0x2E, 0x2E, 255);
constexpr ImU32 kWindowBg = IM_COL32(8, 8, 10, 224);           // rgba(8,8,10,0.88)
constexpr ImU32 kWhite = IM_COL32(255, 255, 255, 255);
constexpr ImU32 kWeak = IM_COL32(0xFF, 0x3B, 0x41, 255);       // damage log: weak spot
constexpr ImU32 kSoft = IM_COL32(0xD6, 0xD6, 0xD6, 255);       // hint text, options
constexpr ImU32 kTabIdle = IM_COL32(0x8F, 0x8F, 0x8F, 255);

// The menu and the damage log are drawn kBoost times the prototype's sizes at the default zoom (1080p: 13 px text
// -> 21 px, menu 560 -> 896 px wide). The user found the prototype sizes too small to read in the game.
constexpr float kBoost = 1.6f;

// ---- fonts: JetBrains Mono Regular/Bold (all text), Barlow Condensed Bold/ExtraBold (title, tabs, log title, HP)
enum class F { Mono, MonoBold, Title, Heavy };
void InitFonts();       // once, after ImGui::CreateContext (before the DX9 backend builds the texture)
// Every frame: the screen scale (height / 1080) and the menu scale (screen scale x window zoom).
void SetScales(float screen, float menu);
bool FontsWanted();     // the sizes for these scales are not built yet (and the mouse is not held)
void RebuildFonts();    // between frames, after ImGui_ImplDX9_InvalidateDeviceObjects (the backend rebuilds)
ImFont* Get(F f, float px);  // the built font closest to px; draw it at px
float FontScale(const ImFont* font, float px);  // for SetWindowFontScale: 1 when the font was built for this size
ImFont* Overlay();           // "Practice Tool Active" (Segoe UI Bold from Windows, as before)
ImTextureID Razium(float* w, float* h);  // the Easter egg picture (decoded on first use), nullptr if not available
float Screen();  // screen scale
float S();       // menu scale: css px -> screen px
inline float P(float css) { return css * S(); }

// ---- text
ImVec2 Measure(F f, float px, const char* s, float spacing = 0, float wrap = 0);
void Text(ImDrawList* dl, F f, float px, ImVec2 pos, ImU32 col, const char* s, float spacing = 0, float wrap = 0);
std::string Ellipsize(F f, float px, const std::string& s, float maxW);
std::string Upper(std::string s);

// ---- hint box (bottom of the menu): the description of what the mouse points at
void SetHint(const std::string& s);
const std::string& Hint();
void ClearHint();

// ---- rows (inside the menu's list child; css px x S())
struct RowOpt {
  bool sub = false;              // nested: right under its parent's name (kSubPad from the left), grey label
  bool locked = false;           // grey, no hover, click does nothing
  std::string lockText;          // right side when locked: "[Infinite HP has priority]"
  std::string desc;              // hint
  bool picked = false;           // list rows: picked item (dark red, "› ")
  // Toggle only (#38): a small triangle at the row's right end that shows / hides a rarely used nested row. The
  // click on it flips *more and does not switch the row. moreOn = what is hidden there is on: accent colour.
  bool* more = nullptr;
  bool moreOn = false;
  const char* moreDesc = "";     // hint while the mouse is on the triangle
};
constexpr float kRowPad = 18, kSubPad = 26;  // left end of a row's name / of a nested row's name, css px
// Two columns inside the list (#38: Cheats, Visuals): Begin, the left groups, Next, the right groups, End. A list
// narrower than two kColMin columns stays one column (the same groups, left ones first).
constexpr float kColMin = 370;
void BeginColumns(const char* id);
void NextColumn();
void EndColumns();
void Group(const char* label);
const std::string& CurrentGroup();  // the last Group() label drawn
// [ON] / [off] at the right; returns true on a click (never when locked).
bool Toggle(const char* id, const char* label, bool on, const RowOpt& o = {});
// A row with any right text (actions, list items). Returns true on a click.
bool Plain(const char* id, const char* label, const std::string& right, ImU32 rightCol, const RowOpt& o = {});
struct NumSpec {
  float min = 0, max = 1, step = 0.1f, def = 1, hardMax = 1000;
  std::string unit;   // "×", " m", " s", ""
  bool integer = false;
};
std::string NumText(float v, const NumSpec& n);
// Slider + < number >; a click on the number types a value (min..hardMax). Returns true when *v changed.
bool Number(const char* id, const char* label, float* v, const NumSpec& n, bool hot, const RowOpt& o = {});
struct DropItem {
  std::string text;
  ImU32 col = 0;  // 0 = normal
};
// Value field with a red caret; the list drops below. Returns the picked index or -1.
int Drop(const char* id, const char* label, const std::vector<DropItem>& items, int cur, const RowOpt& o = {});
// Infinite Glide: mode boxes + [ON]/[off]. Returns the new mode or -1; *toggled = the row was clicked elsewhere.
int Modes(const char* id, const char* label, const std::vector<const char*>& modes, int cur, bool on,
          const RowOpt& o, bool* toggled);
enum class BtnKind { Normal, Primary, Big, Disabled, Small };
struct Btn {
  std::string label;
  BtnKind kind = BtnKind::Normal;
  std::string desc;  // hint
  std::string why;   // Disabled: why (hint + status line on click)
};
struct Slots {
  const char* label = "Slot";
  int first = 1, count = 3, picked = 0;  // numbers shown: first..first+count-1; picked = 0-based
  unsigned saved = 0;                    // bit i: slot i holds something
  std::string desc;
};
// A row of buttons that wraps; with slots on the left the buttons go to the right end. Returns the clicked
// button (-1); *slot = the clicked slot (0-based) or -1.
int Buttons(const char* id, const std::vector<Btn>& b, const Slots* slots = nullptr, int* slot = nullptr);
void Info(const std::string& text, ImU32 col = kText2);
// A list row: label (+ right text) and small buttons at its right end. Returns -2 = the row was clicked,
// i = button i was clicked, -1 = nothing.
int ListRow(const char* id, const std::string& label, const std::string& right, ImU32 rightCol,
            const std::vector<Btn>& btns, const RowOpt& o = {});
// Label + text field (300 px). Returns true when the text changed.
bool TextField(const char* id, const char* label, char* buf, size_t size, const char* placeholder,
               const std::string& desc, bool multiline = false);
struct LegendItem {
  ImU32 col;
  const char* text;
};
void Legend(const std::vector<LegendItem>& items);
enum class KeyState { None, Set, Conflict, Waiting };
// Hotkeys tab: name, group, [key], Bind, x. Returns 1 = Bind clicked, 2 = x clicked, 0.
int KeyRow(const char* id, const char* label, const char* group, const std::string& key, KeyState st, bool canClear,
           const std::string& desc);
// KEY BINDINGS window (#21): a big section heading (a tab's name, Barlow kSectionCss, red line under it) and a
// row: the name (plain text, not clickable) + a key box at the right (click = wait for a key, x = clear).
// Returns 1 = key box clicked, 2 = x clicked, 0.
constexpr float kSectionCss = 17.0f;
void Section(const char* label);
// The menu's header (#35): a small switch with a label, its right end at x1, centred on cy. Returns true on a click.
float PillWidth(const char* label);
bool Pill(const char* id, const char* label, bool on, float x1, float cy, const std::string& desc);
// A green button in the header (#38, UPDATE!), its left end at x0, centred on cy. busy = grey, no click.
float TagWidth(const char* label);
bool Tag(const char* id, const char* label, bool busy, float x0, float cy, const std::string& desc);
int KeyCell(const char* id, const char* label, const std::string& key, KeyState st, const std::string& desc,
            const std::string& keyDesc);
bool Picture(const char* id, ImTextureID tex, float w, float h, const char* caption);  // true = clicked
// #29 Save states tab: one slot (picture 160 x 90 css, texts, buttons stacked at the right). Returns the clicked
// button (also a disabled one: the caller says why) or -1. A click on the row itself does nothing.
struct SaveSlotSpec {
  int number = 1;
  std::string keys;         // "F5 load · Alt+F5 save"
  ImTextureID thumb = 0;    // 0 = no picture
  bool empty = true;
  std::string line1, line2, line3, note;  // mission / place / time, HP, DT; note: an empty slot's grey line
  bool locked = false;      // Speedrun mode: grey
  std::string lockText;     // "[Speedrun mode]"
  std::vector<Btn> btns;
  std::string desc;         // hint for the row
};
int SaveSlot(const char* id, const SaveSlotSpec& s);
void Space(float css);
bool AnyPopupOpen();  // a dropdown is open (the menu must not react to the rows under it)

// Style of ImGui's own windows (confirmations, popups) in the new look. Call after scale changes.
void ApplyImGuiStyle(float s);

}  // namespace ui
