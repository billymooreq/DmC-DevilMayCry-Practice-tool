#pragma once
#include <string>

// Short sounds at exact moments (#34, TRICK TIMING's count-in). A WASAPI stream of the tool's own, in the game's audio
// session (the Windows volume mixer's DmC slider and mute work on it too). The device's clock tells when a sample is
// really heard, so a sound asked for early enough comes out on time whatever the device's delay is.
// The thread and its memory are the tool's: save states do not touch them.
namespace cuesound {

double Now();  // seconds (QueryPerformanceCounter), the time base of Play

enum Kind { kTick, kFirst, kDing };
void Want(bool on, int user = 0);  // the stream runs only while somebody (0 = trick timing, 1 = evade timing) wants it
void Play(Kind k, double heardAt, float volume);  // too late: at once, more than 80 ms late: dropped
void Cancel();                                  // sounds that have not started yet
std::string Status();                           // for the log: delay of the device, how late the last sounds were

}  // namespace cuesound
