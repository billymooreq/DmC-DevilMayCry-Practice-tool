#pragma once
#include <string>
#include <vector>

#include "game.h"

// Vergil's super jump (#34): jump -> Summoned Swords -> Trick Up. Research stand (autorun "vtry"): plays inputs on
// exact game frames and measures how high he goes. Research: docs/vergil.md.
namespace trick {

void OnFrame(const game::World& w);  // game thread, every frame

// One attempt, e.g. "f J@0:6 S@12:3 R@20:3": unit (f = game frames, ms = milliseconds of game time), then
// button@start:hold. Buttons: J jump, S shoot, R evade 2 (Trick Up), T evade 1 (Trick Down), M melee, P special,
// U D L Z = stick up / down / left / right. Waits until he stands still on the ground. Worker thread; the result line.
std::string Try(const std::string& spec);
void SetPad(bool pad);          // inputs through the pretend pad (works without the game in front) or the keyboard
void SnapAt(int frame, const std::string& name);  // the next attempt: DmCPT_dumps\<name>.bmp at that frame
void SetJitter(int us);         // test: frames of 1/60 s +- up to this many microseconds (set the FPS cap higher), 0 = off
void SetPhase(bool on);         // test: a button goes down at a random moment between two frames, like a real one
void SetTrace(bool on);         // every frame of an attempt to DmCPT_dumps\vtrace_<n>.csv

}  // namespace trick
