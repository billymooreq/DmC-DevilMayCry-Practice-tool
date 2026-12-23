#pragma once
#include <string>

// Update from the menu (#38). Once per game start a background thread asks GitHub for the newest release of this
// repository; if it is newer, the header shows UPDATE!. A click downloads dinput8.dll, checks its SHA-256 against the
// one published with it and puts it in place of the running one; it works after a restart of the game. Any problem
// with the check is silent (log only); a problem after the click is told and changes nothing. docs/updater.md.
namespace updater {

enum class State { None, Available, Downloading, Done };
struct View {
  State state = State::None;
  std::string version;  // the newest one, "2.3.0"
  int percent = 0;      // Downloading
  std::string error;    // the last failed try ("" = none)
};

void Start();           // init thread, after LoadConfig: removes the old DLL of the last update, then the check
void SettingChanged();  // Settings > Check for updates was switched on: check now if this start has not yet
View Get();             // any thread; None while the setting is off
void Click();           // the header button

}  // namespace updater
