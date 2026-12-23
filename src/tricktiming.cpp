#include "tricktiming.h"

#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>

#include "config.h"
#include "cuesound.h"
#include "features.h"
#include "imgui.h"
#include "input.h"
#include "menu.h"
#include "inputdisp.h"
#include "log.h"
#include "state.h"
#include "ui.h"
#include "ue3/engine.h"
#include "ue3/ue3.h"
#include "util.h"

namespace tricktiming {
namespace {

// The rule (docs/vergil.md). Letting the shot go in the air starts the action SummonedSwords_Hover. While it runs the
// game takes over the pawn's current speed as a new jump twice: when gravity comes back (kLetGo) and when the action
// ends (kEnd). Trick Up moves him 500 up in one frame, kTeleport after it started: for that frame his speed is
// 500 / dt. If one of the two moments is the very next frame, that speed becomes a jump = the super jump.
// The super dash (#37) is the same with a direction held: the dash in the air moves him 400 forward in one frame, also
// kTeleport after it started, so its windows are the same frames.
// kLetGo: the end of the move's hover window in the game's file (NTCombat_MovementWindow_Hover, a part of its length).
constexpr double kTeleport = 0.2, kEnd = 0.65, kLetGo = 0.358571 * kEnd;
constexpr double kEv[2] = {kLetGo, kEnd};
constexpr double kEps = 0.02;     // of a frame: 14 frames of 1/60 s are "0.2333"
constexpr double kBar = 0.70;     // seconds on the bar
constexpr float kSuperV = 3000;  // his speed (up / along the ground) on the frame after the teleport: far less without the super jump

int FramesTo(double t, double dt) { return (int)std::ceil(t / dt - kEps); }
// Which frame of the hover (1 = the frame the shot was let go) Trick Up must be pressed on.
// Mean over frames 0.5 % shorter ... longer: at 60 FPS 0.2 s and 0.65 s are whole numbers of frames, so with one exact
// length the window would jump by a whole frame each time the FPS moves by 0.1.
double BestFrame(int win, double dt) {
  double sum = 0;
  for (int k = -4; k <= 4; ++k) {
    double d = dt * (1 + k * 0.00125);
    sum += FramesTo(kEv[win], d) - FramesTo(kTeleport, d);
  }
  return std::round(sum / 9);
}

// The green fits itself to the player (#37e): every try, a hit or a miss, tells where the window really was against the bar.
// The mean of the last kFit tries is where the green stands in the next one; it never moves during a try.
constexpr size_t kFit = 30, kFitFrom = 3;
constexpr double kFitMax = 6;    // frames
std::deque<double> g_fit[2];     // g_mu; per window: the window minus where the FPS says it is, frames, for a bar without a lead
double g_fitReal = 0;            // g_mu; the frame they were measured at
double g_shift[2] = {0, 0};      // what is drawn, frames. Written by the game's thread, g_mu held
double Middle(int win, double dt) { return std::max(0.5, BestFrame(win, dt) - 0.5 + g_shift[win]); }  // of the green, frames

double Mean(const std::deque<double>& v, size_t from, size_t to) {
  double m = 0;
  for (size_t i = from; i < to; ++i) m += v[i];
  return m / (to - from);
}
void Fit(double real, double lead) {  // g_mu held; before a try
  const bool known = g_fitReal > 0 && std::fabs(g_fitReal / real - 1) < 0.15;  // another FPS: other windows
  for (int i = 0; i < 2; ++i) {
    const auto& q = g_fit[i].size() >= kFitFrom ? g_fit[i] : g_fit[1 - i];  // the other window knows better than nothing
    g_shift[i] = known && q.size() >= kFitFrom ? std::clamp(Mean(q, 0, q.size()) + lead / real, -kFitMax, kFitMax) : 0;
  }
}
void AddFit(int win, double barAt, int off, double dt, double real, double lead) {  // g_mu held
  if (std::abs(off) > 8) return;  // not meant for this window
  if (g_fitReal > 0 && std::fabs(g_fitReal / real - 1) >= 0.15) g_fit[0].clear(), g_fit[1].clear();
  g_fitReal = real;
  auto& q = g_fit[win];  // the newest first
  q.push_front(barAt - (BestFrame(win, dt) - 0.5) - off - lead / real);
  if (q.size() > kFit) q.pop_back();
  if (q.size() > 5) {  // the last three all say something else: forget the old ones
    double m = Mean(q, 3, q.size()), lo = std::min({q[0], q[1], q[2]}) - m, hi = std::max({q[0], q[1], q[2]}) - m;
    if (lo > 1.5 || hi < -1.5) q.resize(3), g_fit[1 - win].clear();
  }
}

bool InGreen(double pos, double dt) {
  for (int i = 0; i < 2; ++i)
    if (std::fabs(pos / dt - Middle(i, dt)) <= 0.5) return true;
  return false;
}

// The sounds: the first window, then a count-in in equal steps (the shot let go = step 0) to the second one. Each is heard
// at the moment the bar is in the middle of its window (BarPos). dt = real time.
void Count(double letGo, double med, double real, double lead, float volume) {
  auto at = [&](int win) { return letGo + (Middle(win, med) - 1) * real - lead; };
  double end = at(1), step = (end - letGo) / 3;
  cuesound::Cancel();
  cuesound::Play(cuesound::kFirst, at(0), volume);
  cuesound::Play(cuesound::kTick, letGo + step, volume);
  cuesound::Play(cuesound::kTick, letGo + step * 2, volume);
  cuesound::Play(cuesound::kDing, end, volume);
}

// Frames between "the frame after the teleport" (hover time h1) and the nearest window: < 0 early, > 0 late.
// An estimate, a frame off when the frames are uneven; win = which window.
int Offset(double h1, double dt, bool cut, int& win) {
  int best = 0;
  for (int i = 0; i < (cut ? 1 : 2); ++i) {
    int o = (int)std::floor((h1 - kEv[i]) / dt + kEps);
    if (i == 0 || std::abs(o) < std::abs(best)) best = o, win = i;
  }
  return best;
}

// ------------------------------------------------------------------ the delay from the button to the game (#37)
// The game decides by the frame it takes the press in, and that is later than the button: 1-2 frames on the machine it
// was made on, about 3 more on a player's screenshot. So nothing here is a constant: each try tells when the button
// went down and which frame of the game took it. The bar runs ahead by that much, so "the bar is in the green when I press"
// means "the game takes it in the window".
// What is kept is the delay above 1.5 frames (what a game that asks for input once a frame has on average): it stays about
// the same when the FPS changes. The median, and two samples of what was known before: one odd press moves nothing.
struct Delay {
  double d, real;
  bool key;
};
std::deque<Delay> g_delays;  // g_mu
double g_extra = 0;          // g_mu; seconds, saved
double g_delayNow = 0;       // g_mu; the median delay itself, for the screen; 0 = not known yet
std::atomic<bool> g_keys{true};  // the last press came from the keyboard / mouse

double Median(std::vector<double> v) {
  std::sort(v.begin(), v.end());
  size_t n = v.size();
  return n == 0 ? 0 : n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
}
double g_known = 0;  // g_extra when the game started (saved): the two samples of "before"
void AddDelay(double d, double real, bool key) {  // g_mu held
  if (!(d > 0) || d > 0.4) return;
  g_delays.push_front({d, real, key});
  if (g_delays.size() > 60) g_delays.pop_back();
  std::vector<double> same, all;
  for (const Delay& x : g_delays) {
    if (x.key != key) continue;
    if (std::fabs(x.real / real - 1) < 0.25 && same.size() < 15) same.push_back(x.d - 1.5 * x.real);
    if (all.size() < 15) all.push_back(x.d - 1.5 * x.real);
  }
  std::vector<double>& v = same.size() >= 3 ? same : all;
  if (v.size() < 8) v.push_back(g_known), v.push_back(g_known);
  double m = Median(v);
  // the last three all agree on something else (V-Sync switched, another pad): forget the old ones
  if (g_delays.size() > 3 && g_delays[1].key == key && g_delays[2].key == key) {
    double x[3];
    for (int i = 0; i < 3; ++i) x[i] = g_delays[i].d - 1.5 * g_delays[i].real - m;
    if (std::min({x[0], x[1], x[2]}) > real * 0.75 || std::max({x[0], x[1], x[2]}) < -real * 0.75) {
      g_delays.resize(3);
      m = g_known = m + Median({x[0], x[1], x[2]});
    }
  }
  g_extra = std::clamp(m, -1.0 * real, 0.35);
  g_delayNow = g_extra + 1.5 * real;
}
struct Try {
  int off = 0;         // frames, < 0 early
  bool ok = false;     // the super jump happened
  bool held = false;   // Trick Up while the shot was still held: that cancels the shot
  float height = 0;    // above the ground he jumped from; the dash: how far
  bool dash = false;
};
enum class Phase { None, Hover, Pressed, Done };
struct Live {
  Phase ph = Phase::None;
  double h = 0;        // time since the shot was let go
  double at = 0;       // cuesound::Now() when it was let go: the bar runs by the clock, like the sounds
  double stop = 0;     // when the button itself went down (cuesound::Now()): the bar stands still from there
  double stopAt = 0;   // where, seconds on the bar. Never moved again, whatever the game does with the press (#37b)
  int id = 0;          // (log) number of the try
  bool green = false;  // it stands in a green window
  double mark = 0;     // (log) the frame of the game that fits the result; 1 = the shot let go
  double press = -1;   // the same at the frame Trick Up started
  int off = 0;         // of the press
  bool judged = false; // the result is known (off / ok are final)
  bool ok = false;
  bool held = false;   // Trick Up while the shot was still held
  bool dash = false;   // a direction was held: the super dash
  int win = 0;         // the window `off` is counted from
  float height = 0;    // the dash: distance
};

std::mutex g_mu;  // g_l, g_hist, g_opt, g_dt, g_shaky
Live g_l;
std::deque<Try> g_hist;  // newest first, up to kKeep
constexpr size_t kKeep = 100;
Options g_opt;
double g_dt = 1.0 / 60;    // a frame in the character's time (Game / Player speed), median
double g_real = 1.0 / 60;  // the same in real time
double g_show = 1.0 / 60, g_showReal = 1.0 / 60;  // what the bar is drawn for: stands still during a try
bool g_shaky = false;
// How far the bar is ahead of the game, s. g_mu held.
std::atomic<bool> g_unseen{false};  // the wheel, a DirectInput pad: the line runs with the game, not with the button
double Lead(double real) { return g_unseen ? 0.0 : std::max(0.0, real + g_extra); }
std::atomic<float> g_slid{0}, g_back{0};  // see Draw, px
double g_ranAt = 0;  // how far the running bar of the try g_ranId was drawn. g_mu held
int g_ranId = 0;
double g_drawnStop = 0, g_drawnAt = 0;    // the press the bar was already drawn standing at, and where. g_mu held
double Ahead(double real) { return Lead(real) + g_opt.offset / 1000.0; }  // the sounds: Offset is for the ear, the line has to stop where it is
std::atomic<bool> g_on{false};
std::atomic<int> g_who{0};  // 0 no character, 1 Vergil, 2 somebody else
float g_x = -1, g_y = -1;
std::atomic<bool> g_replace{false};

struct Plan {  // see Aim
  bool on = false;     // running
  int win = 0, off = 0;
  uintptr_t tl = 0, hover = 0, trick = 0;  // the timeline, the two actions
  double dt = 0;       // a step
  double tele = 0;     // until the teleport by itself, from the step just done
  double event = 0;    // until the window's moment by itself
  bool teleDone = false, eventDone = false;
  int since = 0;       // steps since the teleport (off <= 0) / the window's moment (off > 0)
  float cur = 0;       // m_CurrentTime of the step just done
  float world = 0;     // the game's clock when the teleport was seen
  double moved = 0;    // how far the teleport went from its own time, frames (log)
};

// game thread only
struct Track {
  unsigned gen = 0;
  bool hover = false, trick = false;  // running on the last frame; trick: Trick Up or the dash in the air
  bool dash = false;       // the trick of this try is the dash
  game::Vec last, from;    // where he was on the last frame / when the trick began
  game::Vec teleAtLoc;     // where the teleport put him
  float dist = 0;
  int readN = 0;           // the frame the game had the button (log)
  float ended = 0;         // time since the teleport
  std::string frames;      // (log) lengths of the frames of this try
  double pressed = 0;      // (log) when the button went down
  double accepted = 0;     // (log) when the game took it
  double barAt = 0;        // (log) where the bar was at the button, frames
  double lead = 0;         // (log)
  double trickRun = 0;
  double teleAt = 0, teleBefore = 0;  // Trick Up's time on the teleport's frame and on the one before (log)
  float lastZ = 0, teleZ = 0;
  bool passed = false;     // at the teleport the game had let him go already
  Plan plan;
  bool planned = false;    // (log)
  double teleH = 0;        // time since the shot was let go, at the teleport
  int wait = 0;
  double trickAge = 1e9;   // since Trick Up started, also before the hover
  bool cut = false;        // the hover ended before its time
  bool teleported = false; // on the last frame
  bool rising = false;     // measuring the height
  int still = 0;           // frames the world stands
  // frames of this hover (1 = the shot let go): now, gravity back, the end, Trick Up, the teleport
  int n = 0, gravN = 0, endN = 0, trickN = 0, teleN = 0;
  int pend = 0, est = 0, win = 0;  // no super jump: frames left to see the window's real frame, the estimate until then
  bool held6 = false;      // the hover has taken him off his fall
  double doneFor = 0;
  float ground = 0;
  std::deque<float> dts;
  int tries = 0;
  double sinceLoad = 0;    // the world or a save state, s
} g_t;

game::Vec Vec3(uintptr_t obj, const char* prop) {
  game::Vec v;
  game::Field f = game::FieldOf(obj, prop);
  if (f.ok()) util::SafeRead(obj + f.off, &v, sizeof v);
  return v;
}

struct Acts {
  double hover = -1, trick = -1, shot = -1;  // shot: the button is held
  bool dash = false;  // trick is the dash in the air, not Trick Up
  uintptr_t hoverObj = 0, trickObj = 0;
};
Acts ReadActs(uintptr_t pawn) {
  Acts r;
  uintptr_t tl = game::GetObj(pawn, "m_Timeline");
  if (!tl) return r;
  game::Field f = game::FieldOf(tl, "m_Actions");
  ue3::TArrayRaw a{};
  if (!f.ok() || !util::Read(tl + f.off, a) || a.num <= 0 || a.num > 64) return r;
  for (int i = 0; i < a.num; ++i) {
    uintptr_t o = util::ReadOr<uintptr_t>(a.data + i * 4);
    if (!o || !ue3::IsObject(o)) continue;
    std::string n = game::GetName(o, "m_DescriptiveName");
    auto has = [&](const char* s) { return n.find(s) != std::string::npos; };
    float t = game::GetFloat(o, "m_RunTime");
    if (has("SummonedSwords_Hover")) r.hover = t, r.hoverObj = o;
    else if (has("RangePressed")) r.shot = t;
    else if (has("TeleportEvade_TrickUp") || has("TeleportEvade_MovingAerial")) {
      if (r.trick >= 0 && r.trick < t) continue;  // the newer one
      r.trick = t, r.trickObj = o, r.dash = !has("TrickUp");
    }
  }
  return r;
}

// A press the game will count in this hover: it takes it some frames after the button went down. g_mu held.
bool Fits(const Live& l, double down, double lead, double real) { return down > l.at - lead - real; }

// Where the bar is at the moment `at`, ahead of the game by `lead` (the button's delay): a press while the bar is in a
// window is a press the game takes in that window.
std::atomic<double> g_testLag{0};  // (test stand) the bar is late by this much and the tool does not know why, s
double BarPos(const Live& l, double at, double dt, double real, double lead) { return dt + (at - l.at + lead - g_testLag) * dt / real; }

// ------------------------------------------------------------------ the button itself
// The game knows of a press only some frames later: too late to stop the bar at once. So a thread of the tool looks at the
// key / pad button bound to Evade 2 and Evade 1 (the dash works with both) every millisecond.
std::atomic<int> g_vk[2];
std::atomic<unsigned> g_padMask[2];
std::atomic<double> g_down{0};  // when one of them went down last
constexpr int kPresses = 8;
std::atomic<double> g_presses[kPresses];  // the last ones
std::atomic<unsigned> g_pressN{0};

// The press the game took at the moment `at`: the last ones are looked at, the one with the usual delay it is. 0 = the
// button was not seen (the wheel, a DirectInput pad). g_mu held.
double PressOf(double at, double real) {
  double best = 0, want = 1.5 * real + g_extra;
  for (auto& a : g_presses) {
    double p = a;
    if (p <= 0 || p >= at || at - p > 0.4) continue;
    if (!best || std::fabs(at - p - want) < std::fabs(at - best - want)) best = p;
  }
  return best;
}

// Calibrate: ten beeps, press the trick button on each. The bar and the sounds then come earlier by as much as the player
// is late (the way of the sound, of the picture and his own).
constexpr double kBeat = 0.6;
constexpr int kLeadIn = 2, kBeats = 10;
struct Calib {
  bool on = false;
  double from = 0;
  std::vector<double> err;
};
Calib g_cal;  // g_mu
std::atomic<bool> g_calOn{false};  // g_cal.on
std::string g_calText;  // g_mu; the last result

void CalibPress(double t) {  // g_mu held
  int i = (int)std::lround((t - g_cal.from) / kBeat);
  double e = t - g_cal.from - i * kBeat;
  if (i >= kLeadIn && i < kLeadIn + kBeats && std::fabs(e) < 0.25) g_cal.err.push_back(e);
}
void CalibEnd() {  // g_mu held
  g_cal.on = g_calOn = false;
  std::vector<double> e = g_cal.err, dev;
  double m = Median(e);
  for (double x : e) dev.push_back(std::fabs(x - m));
  double spread = Median(dev);
  char b[200];
  if (e.size() < 6) snprintf(b, sizeof b, "Calibrate: only %zu presses on the beep, nothing changed", e.size());
  else if (spread > 0.05) snprintf(b, sizeof b, "Calibrate: too uneven, nothing changed. Try again");
  else {
    g_opt.offset = std::clamp((int)std::lround(m * 1000), -150, 150);
    snprintf(b, sizeof b, "Offset set to %+d ms", g_opt.offset);
    MarkConfigDirty();
  }
  g_calText = b;
  LOG("tricktiming: %s (%zu presses, median %+.1f ms, spread %.1f ms)", b, e.size(), m * 1000, spread * 1000);
  menu::Toast(b);
}

void Watch() {
  timeBeginPeriod(1);
  bool was = true;
  double padCheck = 0;
  bool pad = false;
  for (;;) {
    if (!g_on || g_who != 1) {
      was = true;
      Sleep(50);
      continue;
    }
    Sleep(1);
    bool now = false;
    double t = cuesound::Now();
    unsigned mask = g_padMask[0] | g_padMask[1];
    if (state::padFake) {
      now = (state::padFakeButtons & mask) != 0;
    } else if (mask && (pad || t > padCheck)) {  // asking for a pad that is not there is slow: every 3 s
      XINPUT_STATE st{};
      pad = input::RawPadState(&st);
      padCheck = t + 3;
      unsigned b = st.Gamepad.wButtons | (st.Gamepad.bLeftTrigger > 30 ? 0x10000 : 0) | (st.Gamepad.bRightTrigger > 30 ? 0x20000 : 0);
      now = pad && (b & mask);
    }
    bool byPad = now;
    if (int k = state::testKey; k >= 0) now = k != 0;
    else
      for (auto& a : g_vk)
        if (int vk = a) now |= (GetAsyncKeyState(vk) & 0x8000) != 0;
    bool press = now && !was;
    was = now;
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_cal.on && t > g_cal.from + (kLeadIn + kBeats) * kBeat) CalibEnd();
    if (!press || (state::menuOpen && !g_cal.on)) continue;
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    if (pid != GetCurrentProcessId() && !state::padFake) continue;
    if (g_cal.on) {
      CalibPress(t);
      continue;
    }
    g_keys = !byPad;
    g_presses[g_pressN++ % kPresses] = t;
    g_down = t;
  }
}

// "Green always counts". By itself the game decides by the edge between two frames: 0.2 s and 0.65 s are whole numbers of
// frames at 60 and 120 FPS, so a jitter under 1 ms moves the window by a frame and a press in the green is lost. Here the
// bar decides. The teleport and the first window are entries of the timeline's list (LiveExecuteTime against
// m_CurrentTime): Steer sets their time, so each runs on the step it should. The second window is the end of the hover's
// animation: it cannot be held back, so the teleport comes a little before it and the hover is ended right after
// (EndAction). Everything moves by 1-3 frames at most; m_RunTime of an action decides nothing.
struct Entry {  // NTActionGraph_Timeline_ScheduledItem
  uintptr_t item;
  float at;  // LiveExecuteTime
  int repeats, source;
};
struct List {  // m_ScheduledItems: the last one is the next to run
  uintptr_t data = 0;
  std::vector<Entry> e;
  int tele = -1, event = -1;  // DoTeleport of this Trick Up, the hover's "default physics"
};
bool ReadList(const Plan& r, List& q) {
  static_assert(sizeof(Entry) == 16);
  game::Field f = game::FieldOf(r.tl, "m_ScheduledItems");
  ue3::TArrayRaw a{};
  if (!f.ok() || !util::Read(r.tl + f.off, a) || a.num < 0 || a.num > 200) return false;
  q.data = a.data;
  q.e.resize(a.num);
  if (a.num && !util::SafeRead(a.data, q.e.data(), a.num * sizeof(Entry))) return false;
  for (int i = 0; i < a.num; ++i) {
    uint32_t it[10];  // NTActionExecutableItem: +0 callback's object, +4 its name, +C command, +24 time
    if (!util::SafeRead(q.e[i].item, it, sizeof it)) return false;
    if (it[0] == r.trick && ue3::ReadFName(q.e[i].item + 4) == "DoTeleport") q.tele = i;
    if (!it[0] && it[3] && ue3::IsObject(it[3]) && std::fabs(*(float*)&it[9] - kEv[0]) < 0.001 &&
        ue3::ClassNameOf(it[3]) == "NTCommand_CombatDefaultPhysics")
      q.event = i;
  }
  return true;
}
// Everything planned for the same moment moves together (the teleport's animation, its sound).
void Move(List& q, int which, float to) {
  if (which < 0) return;
  float from = q.e[which].at;
  for (Entry& e : q.e)
    if (e.at == from) e.at = to;
}
void WriteList(List& q) {
  std::stable_sort(q.e.begin(), q.e.end(), [](const Entry& a, const Entry& b) { return a.at > b.at; });
  memcpy((void*)q.data, q.e.data(), q.e.size() * sizeof(Entry));
}

void Steer();
void Arrange(Plan& r);
void StopPlan(Plan& r) {
  r.on = false;
  engine::SetEvery(nullptr);
}
void Aim(Plan& r, double barAt, const Acts& a, double dt, double barDt) {  // barAt: the bar at the button, frames
  r = {};
  double x[2];
  for (int i = 0; i < 2; ++i) x[i] = barAt - Middle(i, barDt);
  r.win = std::fabs(x[0]) < std::fabs(x[1]) ? 0 : 1;
  r.off = std::fabs(x[r.win]) <= 0.5 ? 0 : (int)std::lround(x[r.win]);
  if (std::abs(r.off) > 4) return;  // far from a window: the game itself will do
  r.tl = game::GetObj(game::W().pawn, "m_Timeline");
  r.hover = a.hoverObj, r.trick = a.trickObj;
  r.dt = dt;
  r.event = kEv[r.win] - a.hover;
  List q;
  if (r.event <= 0 || !ReadList(r, q) || q.tele < 0 || (r.win == 0 && q.event < 0)) return;
  r.cur = game::GetFloat(r.tl, "m_CurrentTime");
  r.tele = q.e[q.tele].at - r.cur;
  if (r.win == 0) r.event = q.e[q.event].at - r.cur;
  if (std::fabs((r.event - r.tele) / dt - 1 + r.off) > 4) return;  // not what the button did
  r.on = true;
  Arrange(r);
  engine::SetEvery(&Steer);
}
// After a step of the timeline: what the next one runs.
void Arrange(Plan& r) {
  List q;
  if (!ReadList(r, q)) return StopPlan(r);
  const float now = r.cur, hold = r.cur + (float)(6 * r.dt);  // held anew every step; if that stops, it runs by itself
  if (!r.teleDone && (!ue3::IsObject(r.trick) || !game::GetBool(r.trick, "m_Running"))) return StopPlan(r);  // stopped before the teleport
  if (!r.teleDone && q.tele < 0) r.teleDone = true, r.since = 0, r.world = game::GetFloat(game::W().world, "TimeSeconds");
  if (!r.eventDone && (r.win == 0 ? q.event < 0 : r.event <= -3 * r.dt || !ue3::IsObject(r.hover) || !game::GetBool(r.hover, "m_Running"))) {
    r.eventDone = true;
    if (r.off > 0) r.since = 0;
  }
  bool tele = false, event = false;  // on the next step
  if (r.off <= 0) {
    // the second window comes by itself, sometimes a step before its time: be two steps ahead of it
    double ahead = r.win ? (2.2 - r.off) * r.dt : 0;
    tele = !r.teleDone && (r.tele <= r.dt || r.event - r.dt <= ahead);
    event = r.teleDone && r.since >= -r.off;
  } else {
    event = r.event <= r.dt || r.tele <= r.off * r.dt;
    tele = r.eventDone ? r.since >= r.off - 1 : event && r.off == 1 && r.win == 0;  // the second window: seen, not guessed
  }
  if (!r.teleDone) {
    if (tele) r.moved = 1 - r.tele / r.dt;
    Move(q, q.tele, tele ? now : hold);
  }
  if (r.win == 0 && !r.eventDone) Move(q, q.event, event ? now - 0.001f : hold + (float)r.dt / 2);  // never the same time as the teleport: Move
  WriteList(q);
  if (r.teleDone && r.eventDone) StopPlan(r);
}
// Before every event of the game while a plan runs. Not once per game step: the tool's call comes now before, now after
// the timeline's step.
void Steer() {
  Plan& r = g_t.plan;
  const game::World& w = game::W();
  if (!r.on || !w.pawn || !ue3::IsObject(w.pawn) || !ue3::IsObject(r.tl) || game::GetObj(w.pawn, "m_Timeline") != r.tl)
    return StopPlan(r);
  if (game::GetBool(r.tl, "m_InTick")) return;
  float cur = game::GetFloat(r.tl, "m_CurrentTime");
  if (cur != r.cur) {
    double d = cur > r.cur ? cur - r.cur : r.dt;  // it starts from 0 again when the list was empty
    r.cur = cur;
    r.tele -= d, r.event -= d;
    ++r.since;
    Arrange(r);
    if (!r.on) return;
  }
  if (r.win == 1 && r.off == 0 && r.teleDone && !r.eventDone && game::GetFloat(w.world, "TimeSeconds") != r.world) {
    r.eventDone = true;
    if (ue3::IsObject(r.hover) && game::GetBool(r.hover, "m_Running")) engine::Call(r.hover, "EndAction").Invoke();
    StopPlan(r);
  }
}

void Judge(int off, bool ok, int win) {
  if (ok) off = 0;
  else if (!off) off = g_t.passed ? 1 : -1;  // on the edge between two frames: which side was it?
  std::lock_guard<std::mutex> lk(g_mu);
  g_l.off = off, g_l.ok = ok, g_l.judged = true, g_l.win = win;
  g_l.mark = BestFrame(win, g_show) + off;
  if (!g_t.planned) AddFit(win, g_t.barAt, off, g_show, g_showReal, g_t.lead);  // with the help the green decided, not the game
  MarkConfigDirty();
  g_hist.push_front({off, ok, false, 0, g_t.dash});
  if (g_hist.size() > kKeep) g_hist.pop_back();
}

// One line per try: everything needed to see from a player's log why the bar and the game differed.
void LogTry(const Live& l) {
  const Track& t = g_t;
  char press[160];
  if (t.pressed)
    snprintf(press, sizeof press, "%s down %+.1f ms after the shot was let go, taken by the game %.1f ms later (bar at frame %.2f)",
             g_keys ? "key" : "pad", (t.pressed - l.at) * 1000, (t.accepted - t.pressed) * 1000, t.barAt);
  else
    snprintf(press, sizeof press, "button not seen");
  double extra;
  int offset;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    extra = g_extra, offset = g_opt.offset;
  }
  LOG("tricktiming: %s %s %df | %s %.0f | %s | game frames: button %d, trick %d, teleport %d, gravity %d, hover end %d; window %d is frame %.0f, mark %.0f | "
      "%.1f fps, delay over 1.5 frames %+.1f ms, lead %.1f ms, offset %d ms | green %d, fitted %+.2f f, line moved %.1f px after the stop, %.1f back at the stop | help %d off %d moved %+.2f | teleport at %.4f (before %.4f) | frames ms:%s",
      t.dash ? "DASH" : "JUMP", l.ok ? "OK" : l.off < 0 ? "early" : "late", std::abs(l.off), t.dash ? "distance" : "height", l.height, press,
      t.readN, t.trickN, t.teleN, t.gravN, t.endN, l.win + 1, BestFrame(l.win, g_show), l.mark, 1 / g_showReal, extra * 1000, t.lead * 1000, offset, (int)l.green, g_shift[l.win], g_slid.load(), g_back.load(),
      (int)t.planned, t.plan.off, t.plan.moved, t.teleAt, t.teleBefore, t.frames.c_str());
}

class Timing : public features::Feature {
 public:
  Timing() {
    id = "trick_timing";
    name = "Super jump / dash timing";
    group = features::Group::Visuals;
    help = "Vergil only. Super jump: in the air shoot (Summoned Swords), let the shot go, press Trick Up in a green window. "
           "Super dash: the same, but hold a direction first and press Trick Up or Trick Down. "
           "Each window is 1 frame long, so a lower FPS makes it easier.";
  }
  bool Enable(const features::Ctx&) override {
    g_on = true;
    static bool started = false;
    if (!started) started = true, std::thread(Watch).detach();
    return true;
  }
  void Disable() override { g_on = false; }
  bool KeyActive() const override { return !NotVergil(); }
};

class TimingAction : public features::Feature {
 public:
  TimingAction(const char* i, const char* n, const char* h, void (*run)()) : run_(run) {
    id = i;
    name = n;
    help = h;
    group = features::Group::Visuals;
    action = true;
    anywhere = true;
    frontEndOk = true;
    noOverlay = true;
  }
  void Run(const features::Ctx&) override { run_(); }

 private:
  void (*run_)();
};

}  // namespace

std::vector<features::Feature*> CreateFeatures() {
  return {new Timing,
          new TimingAction("trick_timing_clear", "Clear super jump / dash tries", "Empties the list of tries. The green goes back to its usual place and fits itself to you anew.", [] { Clear(); }),
          new TimingAction("trick_timing_reset_position", "Reset super jump / dash position",
                           "Puts the timing bar back to its place. Drag it anywhere while the menu is open.",
                           [] { ResetPosition(); })};
}

bool NotVergil() { return g_who == 2; }

static void OnTick(float worldDt);
constexpr int kFresh = 15;

void OnFrame(const game::World& w) {
  static uintptr_t cls = 0;
  static bool vergil = false;
  if (!w.mission || !w.pawn) {
    g_who = 0;
  } else {
    uintptr_t c = ue3::ObjClass(w.pawn);
    if (c != cls) cls = c, vergil = ue3::IsA(w.pawn, "DVPawn_Vergil");
    g_who = vergil ? 1 : 2;
  }
  Track& t = g_t;
  float volume;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    volume = g_opt.sound;
  }
  cuesound::Want(g_on && g_who == 1 && (volume > 0 || g_calOn));
  game::Field clock = g_on && g_who == 1 ? game::FieldOf(w.world, "TimeSeconds") : game::Field{};
  engine::SetTick(clock.ok() ? w.world + clock.off : 0, &OnTick);
  if (!g_on || g_who != 1 || t.gen != w.gen) {  // off, or another world / a save state loaded: forget the try
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_l.ph != Phase::None) g_l = {}, cuesound::Cancel();
    engine::SetEvery(nullptr);
    t = {};
    t.gen = w.gen;
    if (g_who == 1) t.ground = Vec3(w.pawn, "Location").z;
    return;
  }
  static int keysIn = 0;
  if (--keysIn <= 0) {
    inputdisp::Bound b;
    if (inputdisp::Evade2Keys(w, b)) g_vk[0] = b.vk, g_padMask[0] = b.pad;
    if (inputdisp::Evade1Keys(w, b)) g_vk[1] = b.vk, g_padMask[1] = b.pad;
    keysIn = 120;
  }
  if (w.gameDt > 0) t.still = 0;
  else if (++t.still == 5) cuesound::Cancel();  // paused
}

// Once per step of the game, not per picture: by pictures one step was seen twice and the next two as one, "33 ms
// frames" that never were (docs/vergil.md). The state is the one the last step left.
void OnTick(float worldDt) {
  const game::World& w = game::W();
  Track& t = g_t;
  if (!g_on || g_who != 1 || t.gen != w.gen || !w.pawn || !ue3::IsObject(w.pawn)) return;
  float volume;
  bool exact;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    volume = g_opt.sound;
    exact = g_opt.exact;
  }
  double own = game::GetFloat(w.pawn, "CustomTimeDilation", 1.0f), td = game::GetFloat(w.world, "TimeDilation", 1.0f) * own;
  if (!(own > 0.001) || !(td > 0.001)) own = td = 1;
  double dt = worldDt * own;
  t.dts.push_back((float)dt);
  if (t.dts.size() > 90) t.dts.pop_front();
  {
    std::vector<float> s(t.dts.begin(), t.dts.end());
    std::nth_element(s.begin(), s.begin() + s.size() / 2, s.end());
    double med = s[s.size() / 2];
    int bad = 0;
    // after a save state load the game runs slower for a second (48-53 FPS), then jumps back to 60: only the last frames count
    if ((t.sinceLoad += worldDt / td * own) < 2.5 && t.dts.size() > kFresh) {
      std::vector<float> last(t.dts.end() - kFresh, t.dts.end());
      std::nth_element(last.begin(), last.begin() + kFresh / 2, last.end());
      med = last[kFresh / 2];
    }
    for (float d : t.dts) bad += std::fabs(d / med - 1) > 0.2;
    std::lock_guard<std::mutex> lk(g_mu);
    g_dt = med;
    g_real = med / td;
    if (g_l.ph == Phase::None) Fit(g_showReal, Lead(g_showReal));
    g_shaky = t.dts.size() >= 60 && bad * 10 > (int)t.dts.size();
    // the windows stay where they are during a try, and after it until the FPS really changes
    bool busy = g_l.ph == Phase::Hover || g_l.ph == Phase::Pressed;
    if (!busy && std::fabs(g_real / g_showReal - 1) + std::fabs(g_dt / g_show - 1) > (g_l.ph == Phase::Done ? 0.2 : 0.04))
      g_show = g_dt, g_showReal = g_real;
  }
  uintptr_t p = w.pawn;
  Acts a = ReadActs(p);
  game::Vec loc = Vec3(p, "Location"), vel = Vec3(p, "Velocity");
  float z = loc.z, vz = vel.z;
  auto flat = [](const game::Vec& x, const game::Vec& y) { return std::hypot(x.x - y.x, x.y - y.y); };
  int nt = game::GetByte(p, "NTPhysics");
  const double tick = cuesound::Now();
  bool hoverNew = a.hover >= 0 && !t.hover, trickNew = a.trick >= 0 && (!t.trick || a.trick < t.trickRun);
  t.trickAge = trickNew ? 0 : t.trickAge + dt;
  double med, real, lead, ahead, down = g_down;
  Live l;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    l = g_l;
    med = g_dt, real = g_real;
    lead = Lead(real), ahead = Ahead(real);
    if (trickNew) {  // the game took the button in this frame: how long did that take?
      t.dash = a.dash;
      t.from = t.last, t.dist = 0;
      t.accepted = tick;
      t.pressed = PressOf(tick, real);
      if (t.pressed) AddDelay(tick - t.pressed, real, g_keys);
    }
  }
  auto put = [&] {
    std::lock_guard<std::mutex> lk(g_mu);
    g_l = l;
  };
  // the bar stands where it is at the button
  auto stop = [&](double at) {
    const bool had = l.stop != 0;
    l.stop = at;
    l.stopAt = std::max(0.001, BarPos(l, at, g_show, g_showReal, lead));
    {  // drawn before the game's thread saw the press: exactly there (l.at may have been corrected since)
      std::lock_guard<std::mutex> lk(g_mu);
      if (g_drawnStop == at) l.stopAt = g_drawnAt;
      // the press was before the bar began to run, and only now it turns out to be this one: no jump back
      else if (g_ranId == l.id && !had) l.stopAt = std::max(l.stopAt, g_ranAt);
    }
    l.green = InGreen(l.stopAt, g_show);
  };
  // the game took the press. The line stays where it is, unless it was another, later press
  auto take = [&](double frame) {
    l.dash = t.dash;
    t.lead = lead;
    if (t.pressed ? !l.stop || t.pressed > l.stop + 0.001 : !l.stop) stop(t.pressed ? t.pressed : tick);
    g_unseen = !t.pressed;
    t.barAt = (l.stopAt > 0.001 ? l.stopAt : BarPos(l, l.stop, g_show, g_showReal, lead)) / g_show;
    l.mark = frame;
  };

  if (hoverNew) {
    if (t.rising) l.height = t.dash ? t.dist : l.height, LogTry(l);  // the last try was still flying
    l = {};
    l.id = ++t.tries;
    l.ph = Phase::Hover;
    l.h = a.hover;
    t.cut = t.teleported = t.rising = t.held6 = false;
    t.n = 1, t.gravN = t.endN = t.trickN = t.teleN = t.pend = t.readN = 0;
    t.frames.clear();
    StopPlan(t.plan);
    t.plan = {}, t.planned = false;
    t.doneFor = 0;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      g_show = med, g_showReal = real;
      Fit(real, lead);
    }
    l.at = tick - std::max(0.0, a.hover / med - 1) * real;
    Count(l.at, med, real, ahead, volume);
    if (a.trick >= 0 && t.trickAge < kTeleport) {  // the trick was pressed before the shot was let go
      l.ph = Phase::Pressed;
      l.press = a.hover - t.trickAge;
      t.trickN = 1 - (int)std::lround(t.trickAge / med);
      take(t.trickN);
      if (exact) Aim(t.plan, t.barAt, a, med, g_show), t.planned = t.plan.on;  // on its first frame
    }
  } else if (l.ph != Phase::None) {
    l.h = a.hover >= 0 ? a.hover : l.h + dt;
    ++t.n;
    if (a.hover < 0 && !t.endN) t.endN = t.n;
    if (t.hover && a.hover < 0 && l.h < kEnd - 2 * dt) t.cut = true;
  }
  if (t.n) {
    if (nt != 6) t.held6 = true;
    else if (t.held6 && !t.gravN) t.gravN = t.n;
    if (l.ph != Phase::Done || t.rising) {
      if (t.frames.size() < 900) {
        char b[16];
        snprintf(b, sizeof b, " %.1f", worldDt / td * own * 1000);
        t.frames += b;
      }
      inputdisp::Buttons bt;
      if (!t.readN && inputdisp::ReadButtons(w, bt) && (bt.evade1 || bt.evade2)) t.readN = t.n;
    }
  }
  if (trickNew && a.shot >= 0 && a.hover < 0 && nt != 1) {
    l = {};
    l.ph = Phase::Done;
    l.held = l.judged = true;
    std::lock_guard<std::mutex> lk(g_mu);
    g_hist.push_front({0, false, true, 0, a.dash});
    if (g_hist.size() > kKeep) g_hist.pop_back();
  }
  if (l.ph == Phase::Hover && !trickNew) {
    if (!l.stop && Fits(l, down, lead, real)) stop(down);
    if (l.stop && g_down == l.stop && tick - l.stop > lead + 2 * real + 0.25) {
      LOG("tricktiming: the game did not take the press at %+.1f ms", (l.stop - l.at) * 1000);
      g_down = 0;  // the line stays
    }
    // one frame's clock is not exact: take the start from all frames until the press. A real slip (the game's time and the
    // clock went apart): at once
    if (a.hover >= 0 && !l.stop) {
      double off = tick - (a.hover / med - 1) * real - l.at;
      l.at += std::fabs(off) > 1.5 * real ? off : off * 0.15;
    }
  }
  if (l.ph == Phase::Hover) {
    if (trickNew) {
      l.ph = Phase::Pressed;
      l.press = l.h;
      t.trickN = t.n;
      take(t.n);
      StopPlan(t.plan);
      if (exact && a.hover >= 0) Aim(t.plan, t.barAt, a, med, g_show), t.planned = t.plan.on;
      if (t.planned) l.mark = BestFrame(t.plan.win, g_show) + t.plan.off;
      if (l.press < 0.15) cuesound::Cancel();  // meant for the first window: no count to the second
    } else if (l.h > kEnd + 0.25) {
      l.ph = Phase::Done;  // no trick: not a try
    }
  }
  const float move = t.dash ? flat(loc, t.last) : z - t.lastZ, speed = t.dash ? std::hypot(vel.x, vel.y) : vz;
  if (l.ph == Phase::Pressed && !l.judged && !t.pend) {
    bool fast = speed > kSuperV;
    float since = t.dash ? flat(loc, t.teleAtLoc) : z - t.teleZ;  // moved since the teleport
    if (t.teleported && fast && since < 50 && ++t.wait < 4) {
      // the game drew a frame without moving him: not known yet
    } else if (t.teleported) {
      if (nt == 6 && fast && since >= 50) {
        put();
        Judge(0, true, t.gravN && t.gravN < t.teleN ? 1 : 0);
        std::lock_guard<std::mutex> lk(g_mu);
        l = g_l;
      } else {
        t.pend = 7;
        t.est = Offset(t.teleH + med, med, t.cut, t.win);
      }
      t.rising = true;
      t.ended = 0;
      t.teleported = false;
    } else if (fast || move > 250 || (t.dash && a.trick >= kTeleport + 1.5 * dt)) {
      // Seen, not counted from 0.2 s: with uneven frames that was a frame off. The speed alone is not enough either: the
      // game sometimes makes two steps in one frame, and it is 0 again already. Last case: a dash into a wall.
      t.teleported = true;
      t.teleN = t.n;
      if (!fast && move <= 250) --t.teleN;
      t.teleZ = z, t.teleAtLoc = loc, t.teleH = l.h, t.wait = 0;
      t.passed = nt == 6 || a.hover < 0;
      t.teleAt = a.trick, t.teleBefore = t.trickRun;
    } else if (a.trick < 0) {
      l.ph = Phase::Done;  // stopped before the teleport
    }
  }
  if (t.pend) {  // count the frames to the one the game really used; an early press waits for it
    int ev = t.win ? t.endN : t.gravN;
    if ((t.planned && t.plan.off) || ev || --t.pend == 0) {
      t.pend = 0;
      put();
      // the plan's count is exact, the frames seen from here can be one off
      if (t.planned && t.plan.off) Judge(t.plan.off, false, t.plan.win);
      else Judge(ev ? t.teleN + 1 - ev : t.est, false, t.win);
      std::lock_guard<std::mutex> lk(g_mu);
      l = g_l;
    }
  }
  if (t.rising) {
    t.ended += (float)dt;
    const bool gone = t.dash && flat(loc, t.last) > 250 && std::hypot(vel.x, vel.y) < kSuperV;  // put somewhere else (he fell off)
    if (t.dash && !gone) l.height = t.dist = std::max(t.dist, flat(loc, t.from));
    else if (!t.dash) l.height = std::max(l.height, z - t.ground);
    if ((t.dash ? nt == 1 || gone || t.ended > 1.0f : vz < 0 || nt == 1) && !t.pend) {
      t.rising = false;
      l.ph = Phase::Done;
      {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_hist.empty()) g_hist.front().height = l.height;
      }
      LogTry(l);
    }
  }
  put();
  if (nt == 1 && a.trick < 0) t.ground = z;
  t.hover = a.hover >= 0, t.trick = a.trick >= 0;
  t.trickRun = a.trick;
  t.last = loc;
  t.lastZ = z;
}

// ------------------------------------------------------------------ drawing (render thread)
namespace {
constexpr ImU32 kGreen = IM_COL32(0x5F, 0xD3, 0x8A, 255), kRed = IM_COL32(0xFF, 0x5A, 0x5F, 255),
                kYellow = IM_COL32(0xF2, 0xC1, 0x4E, 255), kWhite = IM_COL32(255, 255, 255, 255),
                kGrey = IM_COL32(0xBE, 0xBE, 0xBE, 255);

std::string OffText(int off) {
  if (off == 0) return "OK";
  char b[32];
  snprintf(b, sizeof b, "%s %df", off < 0 ? "Early" : "Late", std::abs(off));
  return b;
}
}  // namespace

void Draw(bool menuOpen) {
  if (!g_on || g_who != 1) return;
  Live l;
  Options o;
  std::vector<Try> hist;
  double dt, real, lead, delay, middle[2];
  bool shaky, cal;
  int calN = 0;
  int okN = 0, all = 0;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    l = g_l, o = g_opt, dt = g_show, real = g_showReal, shaky = g_shaky;
    lead = Lead(real);
    for (int i = 0; i < 2; ++i) middle[i] = Middle(i, dt);
    if (!l.stop && l.ph == Phase::Hover && !l.held && Fits(l, g_down, lead, real)) {  // the game's thread has not seen it yet
      l.stop = g_down;
      if (g_drawnStop != l.stop) g_drawnStop = l.stop, g_drawnAt = std::max(0.001, BarPos(l, l.stop, dt, real, lead));
      l.stopAt = g_drawnAt;
    }
    delay = g_delayNow, cal = g_cal.on, calN = (int)g_cal.err.size();
    for (const Try& x : g_hist) {
      if (all >= o.history) break;
      hist.push_back(x);
      ++all, okN += x.ok;
    }
  }
  ImVec2 ds = ImGui::GetIO().DisplaySize;
  if (ds.x <= 0 || ds.y <= 0) return;
  const float sc = ui::Screen() * ui::kBoost * std::clamp(o.size, 0.5f, 2.0f);
  auto P = [&](float css) { return css * sc; };
  const float pad = P(8), small = P(11), big = P(17), barH = P(18), W = std::min(ds.x, std::max(P(330), ds.x * std::clamp(o.width, 0.3f, 1.0f)));
  const float yBar = pad + small + P(5), yMarks = yBar + barH + P(3), cellH = P(17), yCells = yMarks + small + P(6),
              yRes = yCells + cellH + P(6),
              yHist = yRes + big + P(6), yEnd = yHist + small + P(4);
  ImVec2 size(W, yEnd + pad);
  static bool held = false;
  if (!held || g_replace) {
    g_replace = false;
    ImVec2 pos = g_x >= 0 ? ImVec2(g_x * ds.x, g_y * ds.y) : ImVec2((ds.x - W) * 0.5f, ds.y * 0.80f);
    ImGui::SetNextWindowPos(pos, ImGuiCond_Always);
  }
  ImGui::SetNextWindowSize(size, ImGuiCond_Always);
  ImGuiWindowFlags fl = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoTitleBar |
                        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings |
                        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoBackground;
  if (!menuOpen) fl |= ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoBringToFrontOnFocus;
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1, 1));
  bool open = ImGui::Begin("##TrickTiming", nullptr, fl);
  ImGui::PopStyleVar(3);
  if (open) {
    ImVec2 p = ImGui::GetWindowPos(), sz = ImGui::GetWindowSize();
    ImVec2 np(std::max(0.0f, std::min(p.x, ds.x - sz.x)), std::max(0.0f, std::min(p.y, ds.y - sz.y)));
    if (np.x != p.x || np.y != p.y) ImGui::SetWindowPos(np);
    if (menuOpen && ImGui::IsWindowHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) held = true;
    if (held && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
      held = false;
      g_x = np.x / ds.x, g_y = np.y / ds.y;
      MarkConfigDirty();
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float bg = o.bg;
    if (menuOpen) bg = std::max(bg, ImGui::IsWindowHovered() ? 0.67f : 0.43f);
    if (bg > 0) dl->AddRectFilled(np, ImVec2(np.x + sz.x, np.y + sz.y), IM_COL32(8, 8, 10, (int)(bg * 255 + 0.5f)), P(3));
    if (menuOpen) dl->AddRect(np, ImVec2(np.x + sz.x, np.y + sz.y), IM_COL32(255, 255, 255, 60), P(3));
    auto text = [&](float x, float y, float px, ImU32 col, const std::string& s, bool bold = false, int align = 0) {
      ui::F f = bold ? ui::F::MonoBold : ui::F::Mono;
      float wd = ui::Measure(f, px, s.c_str()).x;
      if (align == 1) x -= wd;             // x = the right end
      else if (align == 2) x -= wd * 0.5f; // x = the middle
      x = std::clamp(x, np.x + P(2), np.x + sz.x - P(2) - wd);
      float off = std::max(1.0f, std::round(P(1)));
      ui::Text(dl, f, px, ImVec2(x + off, y + off), IM_COL32(0, 0, 0, 200), s.c_str());
      ui::Text(dl, f, px, ImVec2(x, y), col, s.c_str());
      return wd;
    };
    const float x0 = np.x + pad + P(6), x1 = np.x + W - pad, k = (x1 - x0) / (float)kBar;
    auto X = [&](double s) { return x0 + (float)std::clamp(s, -0.02, kBar) * k; };
    char b[96];
    text(np.x + pad, np.y + pad, small, kGrey, "Shot let go");
    snprintf(b, sizeof b, shaky ? "FPS not steady" : "%.0f FPS: window %.0f ms", 1 / real, real * 1000);
    float wt = text(x1, np.y + pad, small, shaky ? kYellow : kGrey, b, false, 1);
    if (delay > 0) {  // from the button to the game: the bar already counts it in
      snprintf(b, sizeof b, "Input delay %.0f ms", delay * 1000);
      text(x1 - wt - P(14), np.y + pad, small, delay > std::max(0.07, 3 * real) ? kYellow : kGrey, b, false, 1);
    }
    // The bar runs by the clock at one speed, ahead of the game by the player's input delay, and stops when the button goes
    // down. It never moves after that: what the game did is in the cells and the text (#37b).
    // Windows: green. The two notches between them: the ticks of the sound's count-in.
    float y0 = np.y + yBar, y1 = y0 + barH;
    const double second = middle[1] * dt;
    double e = -1;
    if (l.ph != Phase::None && !l.held) {
      if (l.stop) e = l.stopAt;
      else {
        e = std::min(BarPos(l, cuesound::Now(), dt, real, lead), l.h + 5 * dt + lead * dt / real);  // the second one: the game is paused
        std::lock_guard<std::mutex> lk(g_mu);
        g_ranId = l.id, g_ranAt = std::min(e, kBar);
      }
      if (!l.stop && e > kBar + 0.1) e = -1;  // no press: empty until the next shot
    }
    {  // (log) did the drawn line move after it stopped, did it jump back when it stopped
      static float ran = 0, stood = 0;
      static int id = 0;
      float x = e > 0 ? X(e) : 0;
      if (id != l.id) id = l.id, ran = stood = 0, g_slid = 0, g_back = 0;
      if (l.ph == Phase::None || !l.stop) ran = x, stood = 0, g_slid = 0, g_back = 0;
      else if (!stood) stood = x, g_back = std::max(0.0f, ran - x);
      else if (std::fabs(x - stood) > g_slid) g_slid = std::fabs(x - stood);
    }
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(60, 60, 66, 230), P(2));
    if (e > 0) dl->AddRectFilled(ImVec2(x0, y0), ImVec2(X(e), y1), IM_COL32(200, 200, 208, 230), P(2));
    for (int i = 1; i < 3; ++i) {
      double at = dt + (second - dt) * i / 3;
      float x = X(at), w = std::max(1.0f, P(1));
      dl->AddRectFilled(ImVec2(x - w, y0), ImVec2(x + w, y1), e >= at ? IM_COL32(20, 20, 24, 255) : IM_COL32(200, 200, 208, 150));
    }
    for (int i = 0; i < 2; ++i) {
      double n = middle[i] + 0.5, at = middle[i] * dt;
      float mid = X(at), hw = std::max((X(n * dt) - X((n - 1) * dt)) * 0.5f, P(1.5f));
      bool lit = e >= at - dt * 0.5;
      if (lit) {  // a glow that fades in 0.25 s and does not change its size
        float g = (float)std::clamp(1 - (BarPos(l, cuesound::Now(), dt, real, lead) - at) / 0.25, 0.0, 1.0);
        for (int q = 1; q <= 3; ++q)
          dl->AddRectFilled(ImVec2(mid - hw - P(3) * q, y0 - P(2) * q), ImVec2(mid + hw + P(3) * q, y1 + P(2) * q),
                            IM_COL32(0x5F, 0xFF, 0x9A, (int)(80 * g)), P(3));
      }
      dl->AddRectFilled(ImVec2(mid - hw, y0), ImVec2(mid + hw, y1), lit ? kGreen : IM_COL32(0x2A, 0x6B, 0x43, 255));
      if (!lit) dl->AddRect(ImVec2(mid - hw, y0), ImVec2(mid + hw, y1), kGreen);
      snprintf(b, sizeof b, "+%df", (int)std::lround(BestFrame(i, dt)) - 1);
      text(mid, np.y + yMarks, small, kGreen, b, true, 2);
    }
    if (l.stop && e > 0) {  // the press: at the end of the bar. Only its colour changes when the result comes
      float x = X(e);
      ImU32 col = !l.judged || l.ok ? kWhite : kRed;
      dl->AddLine(ImVec2(x, y0 - P(4)), ImVec2(x, y1 + P(4)), IM_COL32(0, 0, 0, 230), std::max(4.0f, P(4)));
      dl->AddLine(ImVec2(x, y0 - P(3)), ImVec2(x, y1 + P(3)), col, std::max(2.0f, P(2)));
      dl->AddTriangleFilled(ImVec2(x - P(4), y0 - P(6)), ImVec2(x + P(4), y0 - P(6)), ImVec2(x, y0 - P(1)), col);
    }
    // The result: a cell for each frame around the window, the one the press fell on lights up. Nothing here moves.
    {
      constexpr int kSide = 5;
      const float side = ui::Measure(ui::F::Mono, small, "Early").x + P(8);
      const float cw = std::floor(std::min(P(30), (W - 2 * pad - 2 * side) / (2 * kSide + 1)));
      const float cx = std::round(np.x + W * 0.5f - cw * (kSide + 0.5f)), cy = np.y + yCells;
      const bool known = l.ph != Phase::None && l.press > -1 && l.judged;
      const int hit = std::clamp(l.off, -kSide, kSide);
      for (int i = -kSide; i <= kSide; ++i) {
        const bool on = known && i == hit, mid = i == 0;
        ImVec2 a(cx + cw * (i + kSide), cy), c(a.x + cw - std::max(1.0f, P(1)), cy + cellH);
        dl->AddRectFilled(a, c, on ? (mid ? kGreen : kRed) : mid ? IM_COL32(0x1E, 0x45, 0x2E, 255) : IM_COL32(60, 60, 66, 230), P(2));
        if (mid) dl->AddRect(a, c, kGreen, P(2));
        if (mid) snprintf(b, sizeof b, "OK");
        else snprintf(b, sizeof b, "%+d", on ? l.off : i);
        float wd = ui::Measure(ui::F::MonoBold, small, b).x;
        ui::Text(dl, ui::F::MonoBold, small, ImVec2((a.x + c.x - wd) * 0.5f, cy + (cellH - small) * 0.5f - P(1)),
                 on ? IM_COL32(0, 0, 0, 255) : mid ? kGreen : IM_COL32(150, 150, 156, 255), b);
      }
      text(cx - P(6), cy + (cellH - small) * 0.5f - P(1), small, kGrey, "Early", false, 1);
      text(cx + cw * (2 * kSide + 1) + P(5), cy + (cellH - small) * 0.5f - P(1), small, kGrey, "Late");
    }
    if (cal) {
      snprintf(b, sizeof b, "Press Trick Up on each beep: %d/%d", calN, kBeats);
      text(np.x + pad, np.y + yRes, big * 0.8f, kYellow, b, true);
    } else if (l.ph != Phase::None && l.press > -1) {  // no result before the game shows it (0.2 s after the press)
      if (l.judged) {
        float wd = text(np.x + pad, np.y + yRes, big, l.ok ? kGreen : kRed, OffText(l.off), true);
        const int o = std::abs(l.off);
        if (!l.ok && l.green) snprintf(b, sizeof b, "you were in the green, the game missed by %d frame%s", o, o == 1 ? "" : "s");
        else if (l.dash) snprintf(b, sizeof b, "%s, distance %.0f", l.ok ? "super dash" : "no super dash", l.height);
        else snprintf(b, sizeof b, "%s, height %.0f", l.ok ? "super jump" : "no super jump", l.height);
        text(np.x + pad + wd + P(10), np.y + yRes + (big - small) * 0.6f, small, kWhite, b);
      }
    } else if (l.held) {
      text(np.x + pad, np.y + yRes, big * 0.8f, kRed, "Early: let the shot go first", true);
    } else {
      text(np.x + pad, np.y + yRes + (big - small) * 0.5f, small, kGrey, "Jump, shoot, let go, Trick Up in green. With a direction: super dash");
    }
    // the last tries, newest on the right: green = super jump, red with the frames off
    if (all) {
      snprintf(b, sizeof b, "%d/%d  %d%%", okN, all, (int)std::lround(100.0 * okN / all));
      float wd = text(x1, np.y + yHist, small, kWhite, b, true, 1);
      float x = x1 - wd - P(8);
      for (const Try& h : hist) {
        snprintf(b, sizeof b, h.ok ? "%sOK" : h.held ? "%s--" : "%s%+d", h.dash ? "\xE2\x86\x92" : "", h.off);  // an arrow: the dash
        float cw = ui::Measure(ui::F::Mono, small, b).x + P(6);
        if (x - cw < np.x + pad) break;
        text(x - cw, np.y + yHist, small, h.ok ? kGreen : kRed, b);
        x -= cw;
      }
    } else {
      text(np.x + pad, np.y + yHist, small, kGrey, "No tries yet");
    }
    if (menuOpen && ImGui::IsWindowHovered())
      ui::SetHint("Super jump / dash timing: drag to move (only while the menu is open). Press when the bar gets to a green window: "
                  "it stops where you press. The cell below: how many frames too early (-) or too late (+) it was for the game.");
  }
  ImGui::End();
}

// ------------------------------------------------------------------ settings
Options GetOptions() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_opt;
}

void SetOptions(const Options& o) {
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_opt = o;
    g_opt.size = std::clamp(g_opt.size, 0.5f, 2.0f);
    g_opt.history = std::clamp(g_opt.history, 5, 20);
    g_opt.bg = std::clamp(g_opt.bg, 0.0f, 1.0f);
    g_opt.width = std::clamp(g_opt.width, 0.3f, 1.0f);
    g_opt.sound = std::clamp(g_opt.sound, 0.0f, 1.0f);
    g_opt.offset = std::clamp(g_opt.offset, -150, 150);
  }
  MarkConfigDirty();
}

void Clear() {
  std::lock_guard<std::mutex> lk(g_mu);
  g_hist.clear();
  g_fit[0].clear(), g_fit[1].clear(), g_fitReal = 0;
  if (g_l.ph == Phase::Done) g_l = {};
  MarkConfigDirty();
}

void Calibrate() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_cal.on || !g_on || g_who != 1) return;
  g_calOn = true;
  g_cal = {true, cuesound::Now() + 1.0, {}};
  g_calText = "";
  std::thread([from = g_cal.from, v = std::max(0.5f, g_opt.sound)] {
    for (int i = 0; i < 100 && cuesound::Now() < from - 0.5; ++i) Sleep(5);  // the stream opens
    for (int i = 0; i < kLeadIn + kBeats; ++i) cuesound::Play(i < kLeadIn ? cuesound::kTick : cuesound::kFirst, from + i * kBeat, v);
  }).detach();
}
bool Calibrating(int* presses) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (presses) *presses = (int)g_cal.err.size();
  return g_cal.on;
}

void ResetPosition() {
  g_x = g_y = -1;
  g_replace = true;
  MarkConfigDirty();
}

void LoadJson(const nlohmann::json& j) {
  if (!j.is_object()) return;
  Options o;
  o.size = j.value("size", o.size);
  o.history = j.value("history", o.history);
  o.bg = j.value("bg", o.bg);
  o.width = j.value("width", o.width);
  o.sound = j.value("sound", o.sound);
  o.offset = j.value("offset_ms", o.offset);
  o.exact = j.value("green_counts", o.exact);  // was "exact" while it was on from the start: that value is not read
  SetOptions(o);
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_known = g_extra = std::clamp(j.value("input_delay_ms", 0.0) / 1000, -0.05, 0.35);
    for (int i = 0; i < 2; ++i) {
      g_fit[i].clear();
      const auto v = j.value(i ? "fit_2" : "fit_1", nlohmann::json::array());
      for (const auto& x : v)
        if (x.is_number() && g_fit[i].size() < kFit) g_fit[i].push_back(std::clamp(x.get<double>(), -60.0, 60.0));
    }
    g_fitReal = std::clamp(j.value("fit_frame_ms", 0.0) / 1000, 0.0, 0.2);
  }
  g_x = j.value("x", -1.0f);
  g_y = j.value("y", -1.0f);
}

nlohmann::json SaveJson() {
  Options o = GetOptions();
  nlohmann::json j = {{"size", o.size}, {"history", o.history}, {"bg", o.bg}, {"width", o.width}, {"sound", o.sound},
                      {"green_counts", o.exact}, {"offset_ms", o.offset}};
  {
    std::lock_guard<std::mutex> lk(g_mu);
    j["input_delay_ms"] = std::round(g_extra * 10000) / 10;  // above the usual 1.5 frames
    for (int i = 0; i < 2; ++i) {
      auto v = nlohmann::json::array();
      for (double x : g_fit[i]) v.push_back(std::round(x * 100) / 100);
      j[i ? "fit_2" : "fit_1"] = v;
    }
    j["fit_frame_ms"] = std::round(g_fitReal * 100000) / 100;
  }
  if (g_x >= 0) j["x"] = g_x, j["y"] = g_y;
  return j;
}

void TestLag(double ms) { g_testLag = ms / 1000; }

std::vector<std::string> DebugLines() {
  std::lock_guard<std::mutex> lk(g_mu);
  char b[300];
  std::string h;
  int ok = 0;
  for (const Try& t : g_hist) {
    snprintf(b, sizeof b, " %s%s(%.0f)", t.dash ? "D:" : "", t.held ? "Held" : OffText(t.off).c_str(), t.height);
    h += b;
    ok += t.ok;
  }
  snprintf(b, sizeof b, "on %d who %d | delay %.1f ms (extra %+.1f, %zu samples) offset %d | %.1f fps%s | windows +%df +%df | tries %zu ok %d | newest first:", (int)g_on.load(),
           g_who.load(), g_delayNow * 1000, g_extra * 1000, g_delays.size(), g_opt.offset, 1 / g_dt, g_shaky ? " NOT STEADY" : "", (int)std::lround(BestFrame(0, g_show)) - 1, (int)std::lround(BestFrame(1, g_show)) - 1, g_hist.size(), ok);
  return {std::string(b) + h, "sound: " + cuesound::Status()};
}

}  // namespace tricktiming
