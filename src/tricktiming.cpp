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
// kLetGo: the end of the move's hover window in the game's file (NTCombat_MovementWindow_Hover, a part of its length).
constexpr double kTeleport = 0.2, kEnd = 0.65, kLetGo = 0.358571 * kEnd;
constexpr double kEv[2] = {kLetGo, kEnd};
constexpr double kEps = 0.02;     // of a frame: 14 frames of 1/60 s are "0.2333"
constexpr double kBar = 0.70;     // seconds on the bar
constexpr float kSuperVz = 3000;  // his speed on the frame after the teleport: 0 or falling without the super jump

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

// The sounds: the first window, then a count-in in equal steps (the shot let go = step 0) to the second one. A press has
// to come before the frame it counts on, so the sound sits in the middle of the frame before it. dt = real time.
void Count(double letGo, double med, double real, float volume) {
  auto at = [&](int win) { return letGo + std::max(0.0, BestFrame(win, med) - 1.5) * real; };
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

// From the button to the game (measured, docs/vergil.md): a press counts on the first frame that comes at least this long
// after it. The same for a pad and for a real keyboard. Keys sent by SendInput (the test stand) come a frame later: do not
// set this by them.
std::atomic<bool> g_keys{true};  // the last Trick Up came from the keyboard / mouse (log)
double Delay(double real) { return real; }

struct Try {
  int off = 0;         // frames, < 0 early
  bool ok = false;     // the super jump happened
  bool held = false;   // Trick Up while the shot was still held: that cancels the shot
  float height = 0;    // above the ground he jumped from
};
enum class Phase { None, Hover, Pressed, Done };
struct Live {
  Phase ph = Phase::None;
  double h = 0;        // time since the shot was let go
  double at = 0;       // cuesound::Now() when it was let go: the bar runs by the clock, like the sounds
  double stop = 0;     // when the button itself went down (cuesound::Now()): the bar stands still from there
  double stopAt = 0;   // where, seconds on the bar
  double press = -1;   // the same at the frame Trick Up started
  int off = 0;         // of the press
  bool judged = false; // the result is known (off / ok are final)
  bool ok = false;
  bool held = false;   // Trick Up while the shot was still held
  bool stick = false;  // Evade 2 with the stick held: a dash, not Trick Up
  float height = 0;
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
  bool hover = false, trick = false, dash = false;  // running on the last frame
  double trickRun = 0;
  double teleAt = 0, teleBefore = 0;  // Trick Up's time on the teleport's frame and on the one before (log)
  float lastZ = 0, teleZ = 0;
  bool passed = false;     // at the teleport the game had let him go already
  Plan plan;
  bool planned = false;    // (log)
  double delay = 0;        // from the button to the game's frame that knew of it (log)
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
} g_t;

game::Vec Vec3(uintptr_t obj, const char* prop) {
  game::Vec v;
  game::Field f = game::FieldOf(obj, prop);
  if (f.ok()) util::SafeRead(obj + f.off, &v, sizeof v);
  return v;
}

struct Acts {
  double hover = -1, trick = -1, dash = -1, shot = -1;  // shot: the button is held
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
    double* to = n.find("SummonedSwords_Hover") != std::string::npos ? &r.hover
                 : n.find("TeleportEvade_TrickUp") != std::string::npos ? &r.trick
                 : n.find("TeleportEvade_Moving") != std::string::npos ? &r.dash
                 : n.find("RangePressed") != std::string::npos ? &r.shot : nullptr;
    if (to) *to = game::GetFloat(o, "m_RunTime");
    if (to == &r.hover) r.hoverObj = o;
    if (to == &r.trick) r.trickObj = o;
  }
  return r;
}

// A press the game will count in this hover: the button goes down up to two frames before the game knows of it.
bool Fits(const Live& l, double down, double real) { return down > l.at - 3 * real; }

// Where the bar is at the moment `at`. Ahead of the game by the button's delay: a press while the bar is in a window is
// a press the game counts in that window.
double BarPos(const Live& l, double at, double dt, double real) { return dt + (at - l.at + Delay(real)) * dt / real; }
double BarOff(const Live& l, double dt, double real) {  // frames from the middle of the nearest window
  double e = l.stopAt, a = e / dt - BestFrame(0, dt) + 0.5, b = e / dt - BestFrame(1, dt) + 0.5;
  return std::fabs(a) < std::fabs(b) ? a : b;
}

// ------------------------------------------------------------------ the button itself
// The game knows of a press only on one of its next frames: too late to stop the bar without a jump. So a thread of the
// tool looks at the key / pad button bound to Evade 2 every millisecond.
std::atomic<int> g_vk{0};
std::atomic<unsigned> g_padMask{0};
std::atomic<double> g_down{0};  // when it went down last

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
    if (state::padFake) {
      now = (state::padFakeButtons & g_padMask) != 0;
    } else if (g_padMask && (pad || t > padCheck)) {  // asking for a pad that is not there is slow: every 3 s
      XINPUT_STATE st{};
      pad = input::RawPadState(&st);
      padCheck = t + 3;
      unsigned b = st.Gamepad.wButtons | (st.Gamepad.bLeftTrigger > 30 ? 0x10000 : 0) | (st.Gamepad.bRightTrigger > 30 ? 0x20000 : 0);
      now = pad && (b & g_padMask);
    }
    bool byPad = now;
    if (int vk = g_vk) now |= (GetAsyncKeyState(vk) & 0x8000) != 0;
    if (now && !was && !state::menuOpen) {
      DWORD pid = 0;
      GetWindowThreadProcessId(GetForegroundWindow(), &pid);
      if (pid == GetCurrentProcessId() || state::padFake) g_keys = !byPad, g_down = t;
    }
    was = now;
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
void Aim(Plan& r, const Live& l, const Acts& a, double dt, double barDt) {
  r = {};
  double x[2];
  for (int i = 0; i < 2; ++i) x[i] = l.stopAt / barDt - BestFrame(i, barDt) + 0.5;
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

void Judge(int off, bool ok) {
  if (ok) off = 0;
  else if (!off) off = g_t.passed ? 1 : -1;  // on the edge between two frames: which side was it?
  std::lock_guard<std::mutex> lk(g_mu);
  g_l.off = off, g_l.ok = ok, g_l.judged = true;
  g_hist.push_front({off, ok, false, 0});
  if (g_hist.size() > kKeep) g_hist.pop_back();
}

class Timing : public features::Feature {
 public:
  Timing() {
    id = "trick_timing";
    name = "Super jump timing";
    group = features::Group::Visuals;
    help = "Vergil only. In the air: shoot (Summoned Swords), let the shot go, press Trick Up in a green window. "
           "Do not hold a direction. Each window is 1 frame long, so a lower FPS makes it easier.";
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
          new TimingAction("trick_timing_clear", "Clear super jump tries", "Empties the list of tries.", [] { Clear(); }),
          new TimingAction("trick_timing_reset_position", "Reset super jump timing position",
                           "Puts the timing bar back to its place. Drag it anywhere while the menu is open.",
                           [] { ResetPosition(); })};
}

bool NotVergil() { return g_who == 2; }

static void OnTick(float worldDt);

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
  cuesound::Want(g_on && g_who == 1 && volume > 0);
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
    if (inputdisp::Evade2Keys(w, b)) g_vk = b.vk, g_padMask = b.pad;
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
    for (float d : t.dts) bad += std::fabs(d / med - 1) > 0.2;
    std::lock_guard<std::mutex> lk(g_mu);
    g_dt = med;
    g_real = med / td;
    g_shaky = t.dts.size() >= 60 && bad * 10 > (int)t.dts.size();
    // the windows stay where they are during a try, and after it until the FPS really changes
    bool busy = g_l.ph == Phase::Hover || g_l.ph == Phase::Pressed;
    if (!busy && std::fabs(g_real / g_showReal - 1) + std::fabs(g_dt / g_show - 1) > (g_l.ph == Phase::Done ? 0.2 : 0.04))
      g_show = g_dt, g_showReal = g_real;
  }
  uintptr_t p = w.pawn;
  Acts a = ReadActs(p);
  float z = Vec3(p, "Location").z, vz = Vec3(p, "Velocity").z;
  int nt = game::GetByte(p, "NTPhysics");
  bool hoverNew = a.hover >= 0 && !t.hover, trickNew = a.trick >= 0 && (!t.trick || a.trick < t.trickRun);
  bool dashNew = a.dash >= 0 && !t.dash;
  t.trickAge = trickNew ? 0 : t.trickAge + dt;
  double med, real;
  Live l;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    l = g_l;
    med = g_dt, real = g_real;
  }
  auto put = [&] {
    std::lock_guard<std::mutex> lk(g_mu);
    g_l = l;
  };

  if (hoverNew) {
    l = {};
    l.ph = Phase::Hover;
    l.h = a.hover;
    t.cut = t.teleported = t.rising = t.held6 = false;
    t.n = 1, t.gravN = t.endN = t.trickN = t.teleN = t.pend = 0;
    StopPlan(t.plan);
    t.plan = {}, t.planned = false;
    t.doneFor = 0;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      g_show = med, g_showReal = real;
    }
    l.at = cuesound::Now() - std::max(0.0, a.hover / med - 1) * real;
    Count(l.at, med, real, volume);
    if (a.trick >= 0 && t.trickAge < kTeleport) {  // Trick Up was pressed before the shot was let go
      l.ph = Phase::Pressed;
      l.press = a.hover - t.trickAge;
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
    if (trickNew) t.trickN = t.n;
  }
  if (trickNew && a.shot >= 0 && a.hover < 0 && nt != 1) {
    l = {};
    l.ph = Phase::Done;
    l.held = l.judged = true;
    std::lock_guard<std::mutex> lk(g_mu);
    g_hist.push_front({0, false, true, 0});
    if (g_hist.size() > kKeep) g_hist.pop_back();
  }
  auto stop = [&](double down) {
    l.stop = down;
    l.stopAt = std::max(0.001, BarPos(l, down, g_show, g_showReal));
  };
  if (l.ph == Phase::Pressed && !l.stop) stop(Fits(l, g_down, real * 6) ? g_down.load() : cuesound::Now());  // before the hover
  if (hoverNew && l.ph == Phase::Pressed && exact) Aim(t.plan, l, a, med, g_show), t.planned = t.plan.on;  // on its first frame
  if (l.ph == Phase::Hover && !l.stop) {
    if (Fits(l, g_down, real)) stop(g_down);
    // one frame's clock is not exact: take the start from all frames until the press
    else if (a.hover >= 0) l.at += (cuesound::Now() - (a.hover / med - 1) * real - l.at) * 0.15;
  }
  if (l.ph == Phase::Hover) {
    if (dashNew && l.h < kEnd) l.stick = true;
    if (trickNew) {
      l.ph = Phase::Pressed;
      l.stick = false;
      l.press = l.h;
      double now = cuesound::Now();
      if (!l.stop) stop(now);                              // the button was not seen (the wheel, a DirectInput pad)
      if (now - l.stop > 0.1 && g_down > l.stop) stop(g_down);  // an earlier press that did nothing
      t.delay = now - l.stop;
      StopPlan(t.plan);
      if (exact && a.hover >= 0) Aim(t.plan, l, a, med, g_show), t.planned = t.plan.on;
      if (l.press < 0.15) cuesound::Cancel();  // meant for the first window: no count to the second
    } else if (l.h > kEnd + 0.25) {
      l.ph = Phase::Done;  // no Trick Up: not a try
    }
  }
  if (l.ph == Phase::Pressed && !l.judged && !t.pend) {
    bool fast = vz > kSuperVz;
    if (t.teleported && fast && z < t.teleZ + 50 && ++t.wait < 4) {
      // the game drew a frame without moving him: not known yet
    } else if (t.teleported) {
      if (nt == 6 && fast && z >= t.teleZ + 50) {
        put();
        Judge(0, true);
        std::lock_guard<std::mutex> lk(g_mu);
        l = g_l;
      } else {
        t.pend = 7;
        t.est = Offset(t.teleH + med, med, t.cut, t.win);
      }
      t.rising = true;
      t.teleported = false;
    } else if (fast || z - t.lastZ > 300) {
      // Seen, not counted from 0.2 s: with uneven frames that was a frame off. The speed alone is not enough either: the
      // game sometimes makes two steps in one frame, and it is 0 again already.
      t.teleported = true;
      t.teleN = t.n;
      t.teleZ = z, t.teleH = l.h, t.wait = 0;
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
      Judge(t.planned && t.plan.off ? t.plan.off : ev ? t.teleN + 1 - ev : t.est, false);
      std::lock_guard<std::mutex> lk(g_mu);
      l = g_l;
    }
  }
  if (t.rising) {
    l.height = std::max(l.height, z - t.ground);
    if ((vz < 0 || nt == 1) && !t.pend) {
      t.rising = false;
      l.ph = Phase::Done;
      std::lock_guard<std::mutex> lk(g_mu);
      if (!g_hist.empty()) g_hist.front().height = l.height;
      LOG("tricktiming: %s %df, pressed %.0f ms after the shot was let go, height %.0f, %.1f fps, teleport at %.4f (before: %.4f), %s %.1f ms before, bar %.2f f from the window; frames: gravity %d end %d trick %d teleport %d, stop %.2f f, dt %.1f..%.1f, exact %d off %d window %d moved %+.2f", l.ok ? "OK" : l.off < 0 ? "early" : "late",
          std::abs(l.off), (l.press - med) * 1000, l.height, 1 / med, t.teleAt, t.teleBefore, g_keys ? "key" : "pad", t.delay * 1000,
          BarOff(l, g_show, g_showReal), t.gravN, t.endN, t.trickN, t.teleN, l.stopAt / g_show,
          *std::min_element(t.dts.begin(), t.dts.end()) * 1000, *std::max_element(t.dts.begin(), t.dts.end()) * 1000,
          (int)t.planned, t.plan.off, t.plan.win + 1, t.plan.moved);
    }
  }
  put();
  if (nt == 1 && a.trick < 0) t.ground = z;
  t.hover = a.hover >= 0, t.trick = a.trick >= 0, t.dash = a.dash >= 0;
  t.trickRun = a.trick;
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
  double dt, real;
  bool shaky;
  int okN = 0, all = 0;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    l = g_l, o = g_opt, dt = g_show, real = g_showReal, shaky = g_shaky;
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
    text(x1, np.y + pad, small, shaky ? kYellow : kGrey, b, false, 1);
    // The bar runs by the clock at one speed and stands still from the moment the button goes down (the button itself, not
    // the game's knowledge of it, which comes some frames later): it never jumps. It stays there until the next shot.
    // Windows: green. The two notches between them: the ticks of the sound's count-in.
    float y0 = np.y + yBar, y1 = y0 + barH;
    const double second = (BestFrame(1, dt) - 0.5) * dt;
    double e = -1;
    if (l.ph != Phase::None && !l.held) {
      if (!l.stop && l.ph == Phase::Hover && Fits(l, g_down, real))  // the game's thread has not seen it yet
        l.stop = g_down, l.stopAt = std::max(0.001, BarPos(l, l.stop, dt, real));
      if (l.stop) e = l.stopAt;
      else e = std::min(BarPos(l, cuesound::Now(), dt, real), l.h + 5 * dt);  // the second one: the game is paused
      if (!l.stop && e > kBar + 0.1) e = -1;  // no press: empty until the next shot
    }
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(60, 60, 66, 230), P(2));
    if (e > 0) dl->AddRectFilled(ImVec2(x0, y0), ImVec2(X(e), y1), IM_COL32(200, 200, 208, 230), P(2));
    for (int i = 1; i < 3; ++i) {
      double at = dt + (second - dt) * i / 3;
      float x = X(at), w = std::max(1.0f, P(1));
      dl->AddRectFilled(ImVec2(x - w, y0), ImVec2(x + w, y1), e >= at ? IM_COL32(20, 20, 24, 255) : IM_COL32(200, 200, 208, 150));
    }
    for (int i = 0; i < 2; ++i) {
      double n = BestFrame(i, dt), at = (n - 0.5) * dt;
      float mid = X(at), hw = std::max((X(n * dt) - X((n - 1) * dt)) * 0.5f, P(1.5f));
      bool lit = e >= at - dt * 0.5;
      if (lit) {  // a glow that fades in 0.25 s and does not change its size
        float g = (float)std::clamp(1 - (BarPos(l, cuesound::Now(), dt, real) - at) / 0.25, 0.0, 1.0);
        for (int q = 1; q <= 3; ++q)
          dl->AddRectFilled(ImVec2(mid - hw - P(3) * q, y0 - P(2) * q), ImVec2(mid + hw + P(3) * q, y1 + P(2) * q),
                            IM_COL32(0x5F, 0xFF, 0x9A, (int)(80 * g)), P(3));
      }
      dl->AddRectFilled(ImVec2(mid - hw, y0), ImVec2(mid + hw, y1), lit ? kGreen : IM_COL32(0x2A, 0x6B, 0x43, 255));
      if (!lit) dl->AddRect(ImVec2(mid - hw, y0), ImVec2(mid + hw, y1), kGreen);
      snprintf(b, sizeof b, "+%df", (int)std::lround(n) - 1);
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
    if (l.ph != Phase::None && l.press > -1) {  // no result before the game shows it (0.2 s after the press)
      if (l.judged) {
        float wd = text(np.x + pad, np.y + yRes, big, l.ok ? kGreen : kRed, OffText(l.off), true);
        snprintf(b, sizeof b, "%s, height %.0f", l.ok ? "super jump" : "no super jump", l.height);
        text(np.x + pad + wd + P(10), np.y + yRes + (big - small) * 0.6f, small, kWhite, b);
      }
    } else if (l.held) {
      text(np.x + pad, np.y + yRes, big * 0.8f, kRed, "Early: let the shot go first", true);
    } else if (l.stick) {
      text(np.x + pad, np.y + yRes, big * 0.8f, kYellow, "Let go of the direction", true);
    } else {
      text(np.x + pad, np.y + yRes + (big - small) * 0.5f, small, kGrey, "Jump, shoot, let go, Trick Up in green");
    }
    // the last tries, newest on the right: green = super jump, red with the frames off
    if (all) {
      snprintf(b, sizeof b, "%d/%d  %d%%", okN, all, (int)std::lround(100.0 * okN / all));
      float wd = text(x1, np.y + yHist, small, kWhite, b, true, 1);
      float x = x1 - wd - P(8);
      for (const Try& h : hist) {
        snprintf(b, sizeof b, h.ok ? "OK" : h.held ? "--" : "%+d", h.off);
        float cw = ui::Measure(ui::F::Mono, small, b).x + P(6);
        if (x - cw < np.x + pad) break;
        text(x - cw, np.y + yHist, small, h.ok ? kGreen : kRed, b);
        x -= cw;
      }
    } else {
      text(np.x + pad, np.y + yHist, small, kGrey, "No tries yet");
    }
    if (menuOpen && ImGui::IsWindowHovered())
      ui::SetHint("Super jump timing: drag to move (only while the menu is open). Press Trick Up when the bar gets to a "
                  "green window: it stops where you press. The cell below: how many frames too early (-) or too late (+).");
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
  }
  MarkConfigDirty();
}

void Clear() {
  std::lock_guard<std::mutex> lk(g_mu);
  g_hist.clear();
  if (g_l.ph == Phase::Done) g_l = {};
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
  o.exact = j.value("green_counts", o.exact);  // was "exact" while it was on from the start: that value is not read
  SetOptions(o);
  g_x = j.value("x", -1.0f);
  g_y = j.value("y", -1.0f);
}

nlohmann::json SaveJson() {
  Options o = GetOptions();
  nlohmann::json j = {{"size", o.size}, {"history", o.history}, {"bg", o.bg}, {"width", o.width}, {"sound", o.sound},
                      {"green_counts", o.exact}};
  if (g_x >= 0) j["x"] = g_x, j["y"] = g_y;
  return j;
}

std::vector<std::string> DebugLines() {
  std::lock_guard<std::mutex> lk(g_mu);
  char b[300];
  std::string h;
  int ok = 0;
  for (const Try& t : g_hist) {
    snprintf(b, sizeof b, " %s(%.0f)", t.held ? "Held" : OffText(t.off).c_str(), t.height);
    h += b;
    ok += t.ok;
  }
  snprintf(b, sizeof b, "on %d who %d | %.1f fps%s | windows +%df +%df | tries %zu ok %d | newest first:", (int)g_on.load(),
           g_who.load(), 1 / g_dt, g_shaky ? " NOT STEADY" : "", (int)std::lround(BestFrame(0, g_show)) - 1, (int)std::lround(BestFrame(1, g_show)) - 1, g_hist.size(), ok);
  return {std::string(b) + h, "sound: " + cuesound::Status()};
}

}  // namespace tricktiming
