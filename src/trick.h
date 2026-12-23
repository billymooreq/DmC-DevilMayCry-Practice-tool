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
void SetDevice(int d);          // 0 the pretend pad (works without the game in front), 1 the keyboard and mouse (SendInput; the game in front)
void SnapAt(int frame, const std::string& name);  // the next attempt: DmCPT_dumps\<name>.bmp at that frame
// test: frames of 1/fps s +- up to `us` microseconds, `spike` % of them longer by spikeMs (set the FPS cap higher); us 0 = off
void SetFrames(double fps, int us, int spike, int spikeMs);
void SetPhase(bool on);         // test: a button goes down at a random moment between two frames, like a real one
void SetTrace(bool on);         // every frame of an attempt to DmCPT_dumps\vtrace_<n>.csv

}  // namespace trick
