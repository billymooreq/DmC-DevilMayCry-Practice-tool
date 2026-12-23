#include "config.h"

#include <windows.h>

#include <algorithm>

#include <atomic>
#include <fstream>

#include "damagelog.h"
#include "enemies.h"
#include "features.h"
#include "log.h"
#include "nav.h"
#include "util.h"
#include "speedrun.h"
#include "window_mode.h"
#include "inputdisp.h"
#include "tricktiming.h"
#include "evadetiming.h"
#include "ui.h"
#include "timers.h"
#include "visuals.h"

Config g_cfg;

using nlohmann::json;

static std::wstring ConfigPath() { return util::InExeDir(L"DmCPracticeTool.json"); }

static std::atomic<ULONGLONG> g_dirtyAt{0};

bool LoadConfig() {
  std::ifstream f(ConfigPath());
  if (!f) {
    LOG("config: no DmCPracticeTool.json, using defaults");
    features::LoadJson(json::object(), json::array());
    return false;
  }
  try {
    json j = json::parse(f);
    Config c;
    c.menuKey.vk = j.value("menu_key", c.menuKey.vk);  // up to 0.10: a keyboard key only
    if (j.contains("menu_bind")) {
      hotkeys::Bind b = hotkeys::FromJson(j["menu_bind"]);
      if (!b.Empty()) c.menuKey = b;
    }
    c.showDevTab = j.value("show_dev_tab", c.showDevTab);
    c.saveStateNotices = j.value("savestate_notices", c.saveStateNotices);
    c.labelLoadingOnly = j.value("label_loading_only", c.labelLoadingOnly);
    c.ssAltBinds = j.value("savestate_alt_binds", false);
    c.saveStates = j.value("savestates", j.value("dev_savestates", c.saveStates));  // #29: dev_savestates up to #28
    c.pauseInMenu = j.value("pause_in_menu", c.pauseInMenu);
    c.hideHints = j.value("hide_hints", c.hideHints);
    c.uiColour = ui::ThemeFromKey(j.value("ui_colour", std::string(ui::kThemes[0].key)));
    c.debugMenu = j.value("debug_menu", c.debugMenu);
    c.checkUpdates = j.value("check_updates", c.checkUpdates);
    c.windowMode = std::max(0, winmode::ModeFromKey(j.value("window_mode", std::string("fullscreen")).c_str()));
    c.savesListRows = std::min(40.0f, std::max(2.0f, j.value("saves_list_rows", 6.0f)));
    // config_version 3 = 0.11: the menu has a new size; a window size saved by an older version is not used
    if (j.value("config_version", 1) >= 3 && j.contains("window") && j["window"].is_object()) {
      const json& w = j["window"];
      c.winX = w.value("x", 0.0f);
      c.winY = w.value("y", 0.0f);
      c.winW = w.value("w", 0.0f);
      c.winH = w.value("h", 0.0f);
      // 2.2.0: w is the width of a one-column tab, as before; h is the limit, the window is as high as the tab needs.
      c.winWide = w.value("wide", 0.0f);
      if (w.contains("tab_h") && w["tab_h"].is_object())
        for (auto& it : w["tab_h"].items())
          if (it.value().is_number()) c.winTabH[it.key()] = it.value().get<float>();
      if (j.value("config_version", 1) == 4) c.winW *= 560.0f / 880.0f;  // test builds of 2.2.0 kept the wide size
    }
    if (j.contains("binds_window") && j["binds_window"].is_object()) {  // #21; older configs have none
      const json& w = j["binds_window"];
      c.bindsOpen = w.value("open", false);
      c.bindsX = w.value("x", 0.0f);
      c.bindsY = w.value("y", 0.0f);
      c.bindsW = w.value("w", 0.0f);
      c.bindsH = w.value("h", 0.0f);
    }
    if (j.contains("hooks")) {
      const json& h = j["hooks"];
      c.hookD3D9 = h.value("d3d9", c.hookD3D9);
      c.renderHook = h.value("render", c.renderHook);
      // config_version 1 saved the then-default "present"; the vtable mode replaces it (OBS-safe drawing order).
      if (j.value("config_version", 1) < 2 && c.renderHook == "present") c.renderHook = "vtable";
      c.hookWndProc = h.value("wndproc", c.hookWndProc);
      c.hookDInput = h.value("dinput", c.hookDInput);
      c.hookXInput = h.value("xinput", c.hookXInput);
      c.hookCursor = h.value("cursor", c.hookCursor);
    }
    if (j.contains("debug")) {
      const json& d = j["debug"];
      c.debugMenuOpenAtStart = d.value("menu_open_at_start", c.debugMenuOpenAtStart);
      c.dumpArrayLimit = d.value("dump_array_limit", c.dumpArrayLimit);
      c.peLog = d.value("pe_log", c.peLog);
      c.peLogFilter = d.value("pe_log_filter", c.peLogFilter);
    }
    if (j.contains("features") && j["features"].is_object()) c.features = j["features"];
    if (j.contains("presets") && j["presets"].is_array()) c.presets = j["presets"];
    g_cfg = c;
    features::LoadJson(c.features, c.presets);
    if (!g_cfg.ssAltBinds) {  // #30: once per config - the old default Shift+F5-F9 save keys become Alt+F5-F9
      int moved = features::MigrateSaveStateBinds();
      g_cfg.ssAltBinds = true;
      LOG("config: save-state keys: %d old default Shift+F5-F9 bind(s) moved to Alt+F5-F9", moved);
      if (moved) MarkConfigDirty();
    }
    if (j.contains("navigation")) nav::LoadJson(j["navigation"]);
    if (j.contains("enemies")) enemies::LoadJson(j["enemies"]);
    if (j.contains("damage_log")) damagelog::LoadJson(j["damage_log"]);
    if (j.contains("visuals")) visuals::LoadJson(j["visuals"]);
    if (j.contains("timers")) timers::LoadJson(j["timers"]);
    if (j.contains("input_display")) inputdisp::LoadJson(j["input_display"]);
    if (j.contains("trick_timing")) tricktiming::LoadJson(j["trick_timing"]);
    if (j.contains("evade_timing")) evadetiming::LoadJson(j["evade_timing"]);
    if (j.contains("speedrun")) speedrun::LoadJson(j["speedrun"]);
    LOG("config: loaded (menu_key=%s render=%s d3d9=%d wndproc=%d dinput=%d xinput=%d cursor=%d presets=%zu)",
        hotkeys::Text(c.menuKey).c_str(), c.renderHook.c_str(), c.hookD3D9, c.hookWndProc, c.hookDInput, c.hookXInput, c.hookCursor,
        c.presets.size());
    return true;
  } catch (const std::exception& e) {
    LOG("config: parse error: %s (defaults kept)", e.what());
    return false;
  }
}

bool SaveConfig() {
  g_dirtyAt = 0;
  Config& c = g_cfg;
  features::SaveJson(c.features, c.presets);
  json j;
  j["config_version"] = 5;
  j["menu_key"] = c.menuKey.vk;  // read by older versions of the tool
  j["menu_bind"] = hotkeys::ToJson(c.menuKey);
  j["show_dev_tab"] = c.showDevTab;
  j["savestates"] = c.saveStates;
  j["savestate_notices"] = c.saveStateNotices;
  j["savestate_alt_binds"] = true;
  j["label_loading_only"] = c.labelLoadingOnly;
  j["pause_in_menu"] = c.pauseInMenu;
  j["hide_hints"] = c.hideHints;
  j["ui_colour"] = ui::kThemes[c.uiColour].key;
  j["debug_menu"] = c.debugMenu;
  j["check_updates"] = c.checkUpdates;
  j["window_mode"] = winmode::ModeKey(c.windowMode);
  j["saves_list_rows"] = c.savesListRows;
  if (c.winW > 0) {
    j["window"] = {{"x", c.winX}, {"y", c.winY}, {"w", c.winW}, {"h", c.winH}};
    if (c.winWide > 0) j["window"]["wide"] = c.winWide;
    if (!c.winTabH.empty()) j["window"]["tab_h"] = c.winTabH;
  }
  j["binds_window"] = {{"open", c.bindsOpen}, {"x", c.bindsX}, {"y", c.bindsY}, {"w", c.bindsW}, {"h", c.bindsH}};
  j["hooks"] = {{"d3d9", c.hookD3D9},     {"render", c.renderHook}, {"wndproc", c.hookWndProc},
                {"dinput", c.hookDInput}, {"xinput", c.hookXInput}, {"cursor", c.hookCursor}};
  j["debug"] = {{"menu_open_at_start", c.debugMenuOpenAtStart},
                {"dump_array_limit", c.dumpArrayLimit},
                {"pe_log", c.peLog},
                {"pe_log_filter", c.peLogFilter}};
  j["features"] = c.features;
  j["presets"] = c.presets;
  j["navigation"] = nav::SaveJson();
  j["enemies"] = enemies::SaveJson();
  j["damage_log"] = damagelog::SaveJson();
  j["visuals"] = visuals::SaveJson();
  j["timers"] = timers::SaveJson();
  j["input_display"] = inputdisp::SaveJson();
  j["trick_timing"] = tricktiming::SaveJson();
  j["evade_timing"] = evadetiming::SaveJson();
  j["speedrun"] = speedrun::SaveJson();
  std::ofstream f(ConfigPath(), std::ios::trunc);
  if (!f) {
    LOG("config: cannot write DmCPracticeTool.json");
    return false;
  }
  f << j.dump(2) << "\n";
  LOG("config: saved");
  return true;
}

void MarkConfigDirty() { g_dirtyAt = GetTickCount64(); }

void ConfigAutosaveTick() {
  ULONGLONG t = g_dirtyAt;
  if (t && GetTickCount64() - t > 1000) SaveConfig();
}
