#pragma once
#include <string>
#include <vector>

#include "game.h"
#include "json.hpp"

// Visuals > EVADE TIMING (#36): practice the Demon Evade. A bar counts down to the nearest hit that is coming at the
// player, with the game's own window in green; after the press it says "Demon Evade!", "Early 3f", "Late 2f" or "Hit".
// Only reads the game. Research and numbers: docs/evade.md.
namespace features {
class Feature;
}

namespace evadetiming {

std::vector<features::Feature*> CreateFeatures();  // registered by feature_list.cpp

void OnFrame(const game::World& w);  // game thread, every frame
bool WantsEvents();
void OnEvent(uintptr_t self, uintptr_t fn, void* parms, bool after);  // ProcessEvent observer, game thread
void Draw(bool menuOpen);                                              // render thread

struct Options {
  float size = 1.0f;   // 0.5..2
  int history = 10;    // 5..20 last tries shown
  float bg = 0.6f;     // 0..1
  float width = 0.4f;  // 0.3..1 of the screen
  float sound = 0.5f;  // volume 0..1, 0 = off
};
Options GetOptions();
void SetOptions(const Options& o);  // + autosave
void Clear();
void ResetPosition();

void LoadJson(const nlohmann::json& j);  // DmCPracticeTool.json "evade_timing"
nlohmann::json SaveJson();

std::vector<std::string> DebugLines();  // autorun "evt"
// Test stand (autorun "evt sweep"): presses Demon + evade on a pretend pad the given number of frames before the
// predicted hit, one offset per attack. mods: J = jump first, N = no Demon, U/D/L/Z = the stick.
void Sweep(const std::vector<int>& framesBefore, const std::string& mods);
int SweepLeft();
std::string BossAttackNow(float* time);  // "Mundus_Atck_SlamR", seconds in it; "" = none

}  // namespace evadetiming
