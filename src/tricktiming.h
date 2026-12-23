#pragma once
#include <string>
#include <vector>

#include "game.h"
#include "json.hpp"

// Visuals > TRICK TIMING (#34): practice Vergil's super jump (Vergil's Downfall): in the air shoot Summoned Swords, let
// the shot button go, press Trick Up on the right frame. Shows a time bar from the moment the shot is let go, the two
// windows (each exactly one frame of the current FPS), where Trick Up was pressed, the result and the last tries.
// Only reads the game, except "Green always counts" (Options::exact). Research and numbers: docs/vergil.md.
namespace features {
class Feature;
}

namespace tricktiming {

std::vector<features::Feature*> CreateFeatures();  // registered by feature_list.cpp

void OnFrame(const game::World& w);  // game thread, every frame
void Draw(bool menuOpen);            // render thread

bool NotVergil();  // in a mission with somebody else than Vergil: the row is grey, the key is left to the game

struct Options {
  float size = 1.0f;  // 0.5..2
  int history = 10;   // 5..20 last tries shown
  float bg = 0.6f;    // 0..1
  float width = 0.6f; // 0.3..1 of the screen
  float sound = 0.5f; // volume 0..1, 0 = off
  int offset = 0;     // ms: the sounds come earlier (+) / later (-); the result does not depend on it
  bool exact = false;  // a press in the green is always a super jump (tricktiming.cpp Aim); off: user, 2026-12-22
};
Options GetOptions();
void SetOptions(const Options& o);  // + autosave
void Clear();
void ResetPosition();
void Calibrate();  // ten beeps to press on: sets Options::offset
bool Calibrating(int* presses = nullptr);

void LoadJson(const nlohmann::json& j);  // DmCPracticeTool.json "trick_timing"
nlohmann::json SaveJson();

void TestLag(double ms);  // (test stand) the bar is late and the tool does not know it
std::vector<std::string> DebugLines();  // autorun "tricktiming"

}  // namespace tricktiming
