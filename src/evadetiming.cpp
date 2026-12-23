#include "evadetiming.h"
#include "proxy.h"

#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>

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
#include "visuals.h"

namespace evadetiming {
namespace {

using game::GetBool;
using game::GetFloat;
using game::GetObj;
using game::Vec;

// The rule (docs/evade.md). An evade leaves an invisible double of the player where he stood and takes it back T
// seconds later (0.18 s Demon Evade, 0.2 s the others: the action's m_LastSecondEvadeTime). An attack that touches the
// double in that time = evaded in the last moment; with a Demon evade that is the Demon Evade.
constexpr double kDemonT = 0.18;
constexpr double kBar = 1.0;    // seconds before the hit on the bar
constexpr double kAfter = 0.1;  // and after it
constexpr double kSeen = 3.0;   // a hit is looked for this far ahead

// ------------------------------------------------------------------ results
// Normal: in time, but not a Demon evade. Inside: in time, but he was still inside the attack when it hit (it hits an area
// at once - Mundus' fist - and the evade did not carry him out of it yet).
enum class Kind { Ok, Normal, Early, Late, Hit, Inside };
struct Try {
  Kind k = Kind::Hit;
  int f = 0;  // frames off
};
struct Live {
  bool on = false;       // a hit is coming (or its result is shown)
  std::string name;
  double hit = 0;        // cuesound::Now() when it lands
  double window = kDemonT;  // real seconds
  double stop = 0;       // the press (cuesound::Now()), 0 = none yet
  double stopAt = 0;     // where: real seconds before the hit
  bool judged = false;
  Try t;
  int before = 0;        // Ok / Normal / Inside: frames between the evade and the hit
  bool area = false;     // an area hit: he has to be out of it, so only the start of the green window works
  double judgedAt = 0;
};

std::mutex g_mu;  // g_l, g_hist, g_opt, g_show*
Live g_l;
std::deque<Try> g_hist;  // newest first
constexpr size_t kKeep = 100;
Options g_opt;
double g_real = 1.0 / 60;  // a frame in real seconds, median
double g_winShow = kDemonT;
std::atomic<bool> g_on{false};
std::atomic<bool> g_active{false};  // on and in a mission
std::atomic<bool> g_vergil{false};
double WindowT() { return g_vergil ? 0.2 : kDemonT; }  // Vergil has no Demon Evade: the ordinary window
float g_x = -1, g_y = -1;
std::atomic<bool> g_replace{false};

// ------------------------------------------------------------------ classes and names
enum : uint32_t { kEvade = 1, kDemonEvade = 2, kStrike = 4, kMover = 8, kExplCmd = 32, kAttack = 64, kPain = 128,
                  kBoss = 256, kStartCmd = 512, kExplosion = 1024, kDebris = 2048, kKnown = 1u << 31 };
uint32_t Flags(uintptr_t o) {
  static std::unordered_map<uintptr_t, uint32_t> cache;  // game thread
  uintptr_t c = ue3::ObjClass(o);
  if (!c) return 0;
  uint32_t& f = cache[c];
  if (f) return f;
  f = kKnown;
  auto is = [&](const char* n) { return ue3::IsChildOf(c, n); };
  if (is("DVAction_PlayerEvade") || is("DVAction_TeleportEvade_DLC")) f |= kEvade;  // the second one: Vergil
  if (is("DVAction_Dante_DemonSkillEvade") || is("DVAction_Dante_DemonSkillEvade_Aerial")) f |= kDemonEvade;
  if (is("NTCombat_ProcessStrike")) f |= kStrike;
  if (is("DVCombat_MundusAttackObject_Single")) f |= kMover | kDebris;
  if (is("NTCombat_Projectile") || is("NTCombat_ProjectileTargeted") || is("NTCombat_Ballistic") || is("DVHomingMissile") ||
      is("DVCombat_RicoShotProjectile"))
    f |= kMover;
  if (is("NTCommand_Explosion")) f |= kExplCmd;
  if (is("NTCommand_ProcessStart")) f |= kStartCmd;
  if (is("NTAction_Attack") || ue3::ClassNameOf(o).find("RangedAttack") != std::string::npos) f |= kAttack;  // Pathos, Harpy: a class of their own
  if (is("NTPainVolume")) f |= kPain;
  if (is("NTExplosion")) f |= kExplosion;
  if (is("DVPawn_Boss")) f |= kBoss;
  return f;
}
struct Names {
  int onStart = -1, internal = -1, contacted = -1, started = -1, tick = -1, toggle = -1, touch = -1;
  bool Ok() {
    if (internal >= 0) return true;
    onStart = ue3::FindNameIndex("OnStart");
    toggle = ue3::FindNameIndex("OnToggle");
    touch = ue3::FindNameIndex("Touch");
    contacted = ue3::FindNameIndex("Callback_Contacted");
    started = ue3::FindNameIndex("ProcessStarted");
    tick = ue3::FindNameIndex("Tick");
    internal = ue3::FindNameIndex("ContactInternal");
    return internal >= 0;
  }
} g_n;

bool Loc(uintptr_t a, Vec& v) {
  game::Field f = game::FieldOf(a, "Location");
  return f.ok() && util::Read(a + f.off, v);
}
float Dist(Vec a, Vec b) { return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z)); }
std::vector<uintptr_t> Array(uintptr_t o, const char* name, int max = 64) {
  std::vector<uintptr_t> out;
  game::Field f = game::FieldOf(o, name);
  ue3::TArrayRaw a{};
  if (!f.ok() || !util::Read(o + f.off, a) || a.num <= 0 || a.num > max || !a.data) return out;
  for (int i = 0; i < a.num; ++i) {
    uintptr_t p = util::ReadOr<uintptr_t>(a.data + i * 4);
    if (p && ue3::IsObject(p)) out.push_back(p);
  }
  return out;
}

// ------------------------------------------------------------------ what was learned from real hits
// Where in an attack the hit lands is known only from hits: the game schedules when a strike starts, not when it gets to
// the player. "S:" strike definition -> seconds from its start to the hit; "E:" the same for an explosion; "A:" attack
// name -> moments of its hits (for attacks without strikes: driven by the level script); "M:" class -> distance at which
// a thing in flight hits.
// Mundus' own are measured (docs/evade.md): his strikes come from the animation and the level script, the game's schedule
// says nothing about them. A real hit corrects them.
std::map<std::string, std::vector<float>> g_learn = {
    {"A:Mundus_Atck_SlamR", {2.09f}},      {"A:Mundus_Atck_SlamL", {2.03f}},
    {"A:Mundus_Atck_DoubleSlam", {2.06f}}, {"A:Mundus_Atck_TripleSlamR", {2.10f, 3.59f, 5.05f}},
    {"A:Mundus_Atck_Swipe_L", {2.35f}},    {"A:Mundus_Atck_Swipe_R", {2.35f}},
};
// attack name -> hits an area at once
std::map<std::string, bool> g_area = {{"Mundus_Atck_SlamR", true}, {"Mundus_Atck_SlamL", true},
                                      {"Mundus_Atck_DoubleSlam", true}, {"Mundus_Atck_TripleSlamR", true}};
const std::string& IdOf(uintptr_t def) {
  static std::unordered_map<uintptr_t, std::string> ids;
  static unsigned gen = 0;
  if (gen != game::W().gen) ids.clear(), gen = game::W().gen;
  std::string& s = ids[def];
  if (s.empty()) s = ue3::PathName(def);
  return s;
}
float Learned(const std::string& k, float def) {
  auto it = g_learn.find(k);
  return it == g_learn.end() || it->second.empty() ? def : it->second[0];
}
void Learn(const std::string& k, float v, bool many = false) {
  std::vector<float>& l = g_learn[k];
  for (float& x : l)
    if (!many || std::fabs(x - v) < 0.2f) {
      x += (v - x) * (std::fabs(x - v) > 0.1f ? 1.0f : 0.5f);
      return;
    }
  l.push_back(v);
  std::sort(l.begin(), l.end());
}
// "Mundus_Combat.Actions.Mundus_Atck_GoopSweepR" -> "GoopSweepR"
std::string Pretty(std::string s) {
  if (size_t p = s.rfind('.'); p != std::string::npos) s = s.substr(p + 1);
  if (s.find("RangedAttack") != std::string::npos) return "Ranged attack";
  for (const char* cut : {"Attack_", "Atck_", "Action_"})
    if (size_t p = s.find(cut); p != std::string::npos && p + strlen(cut) < s.size()) s = s.substr(p + strlen(cut));
  for (char& c : s)
    if (c == '_') c = ' ';
  return s.size() > 28 ? s.substr(0, 28) : s;
}

// ------------------------------------------------------------------ game thread state
struct Threat {
  uintptr_t key = 0;
  std::string name;
  double in = 1e9;  // world seconds
  const char* how = "";
  bool area = false;
};
struct Mover {
  Vec last;
  float dist = 0, closing = 0;
  double born = 0;
  bool dante = false;
};
struct Attempt {
  bool on = false;
  int step = 0;
  double t = 0, real = 0;  // world time, clock
  float window = 0;
  uintptr_t ids = 0;  // the double's list of contacts (TArray), game memory
  bool demon = false, inTime = false;
  Vec spot;
  float r = 40, h = 180;
  double predicted = 1e9;  // world time of the hit expected when it started
  std::string mods;
};
struct Game {
  unsigned gen = 0;
  int step = 0;
  double now = 0;  // world time, sum of steps
  double dt = 1.0 / 60, scale = 1;  // scale: real seconds per world second
  std::deque<float> dts;
  std::unordered_map<uintptr_t, double> strikes;  // running strike processes -> start
  std::unordered_map<uintptr_t, Mover> movers;
  int volStep = -1;           // Callback_Contacted: the strike that touches something now
  uintptr_t volProc = 0;
  uintptr_t by = 0;           // the attack object whose event runs now
  int byStep = -1;
  Threat cur;
  double curHit = 0;          // world time
  Attempt a;
  int hitStep = -1;           // the last hit the player took
  double hitT = -1e9, hitReal = 0;
  bool hitOpen = false;       // may still become "Late"
  std::string log;
  double pastT = -1e9;        // the last hit that landed or was evaded
  double cueFor = 0;
} g;

std::atomic<int> g_vk[2];
std::atomic<unsigned> g_pad[2];
std::atomic<double> g_down{0};

void Watch() {  // the evade button itself, every millisecond (as tricktiming)
  timeBeginPeriod(1);
  bool was = true, pad = false;
  double padCheck = 0;
  for (;;) {
    if (!g_active) {
      was = true;
      Sleep(50);
      continue;
    }
    Sleep(1);
    unsigned mask = g_pad[0] | g_pad[1];
    double t = cuesound::Now();
    bool now = false;
    if (state::padFake) {
      now = (state::padFakeButtons & mask) != 0;
    } else if (mask && (pad || t > padCheck)) {
      XINPUT_STATE st{};
      pad = input::RawPadState(&st);
      padCheck = t + 3;
      unsigned b = st.Gamepad.wButtons | (st.Gamepad.bLeftTrigger > 30 ? 0x10000 : 0) | (st.Gamepad.bRightTrigger > 30 ? 0x20000 : 0);
      now = pad && (b & mask);
    }
    for (auto& vk : g_vk)
      if (int k = vk) now |= (GetAsyncKeyState(k) & 0x8000) != 0;
    if (now && !was && !state::menuOpen) {
      DWORD pid = 0;
      GetWindowThreadProcessId(GetForegroundWindow(), &pid);
      if (pid == GetCurrentProcessId() || state::padFake) g_down = t;
    }
    was = now;
  }
}

// ------------------------------------------------------------------ test stand
struct Stand {
  std::vector<int> list;
  size_t at = 0;
  std::string mods;
  int down = 0;        // step the button went down, 0 = up
  bool jumped = false, armed = false;
  double again = 0;    // world time before which it does nothing
} g_st;
std::mutex g_stMu;
std::atomic<int> g_left{0};

void StandTick() {
  if (!g_left) return;
  std::lock_guard<std::mutex> lk(g_stMu);
  auto bit = [](unsigned m, bool on) { on ? state::padFakeButtons |= m : state::padFakeButtons &= ~m; };
  if (g_st.down) {
    if (g.step - g_st.down < 4) return;
    bit(0x100, false);
    if (g_vergil) dinject::Key(0x2A, false);
    state::padFakeLX = state::padFakeLY = 0;
    g_st.down = 0;
    g_st.jumped = false;
    g_st.again = g.now + 1.2;
    if (++g_st.at >= g_st.list.size()) {
      g_left = 0;
      state::padFakeButtons = 0;
      return;
    }
    g_left = (int)(g_st.list.size() - g_st.at);
    return;
  }
  bool demon = g_st.mods.find('N') == std::string::npos;
  bit(0x20000, demon);
  if (g.now < g_st.again || !g.cur.key) return;
  double left = g.curHit - g.now;
  if (g_st.mods.find('J') != std::string::npos && !g_st.jumped) {
    if (left < 0.62 && left > 0.4) bit(0x1000, true), g_st.jumped = true;
    return;
  }
  if (g_st.jumped && left < 0.5) bit(0x1000, false);
  double want = g_st.list[g_st.at] * g.dt;
  if (left > want + g.dt * 0.5 || left < want - g.dt * 1.5) return;
  for (char c : g_st.mods) {
    if (c == 'U') state::padFakeLY = 32767;
    if (c == 'D') state::padFakeLY = -32767;
    if (c == 'L') state::padFakeLX = -32767;
    if (c == 'Z') state::padFakeLX = 32767;
  }
  bit(0x100, true);
  if (g_vergil) dinject::Key(0x2A, true);  // the DLC does not read the pretend pad
  g_st.down = g.step;
}

// ------------------------------------------------------------------ judging
void Judge(Kind k, int f, double hitT, const char* why) {
  Live l;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (k == Kind::Late && g_l.judged && g_l.t.k == Kind::Hit && !g_hist.empty() && g_hist.front().k == Kind::Hit) {
      g_hist.front() = {k, f};  // the hit already in the list turns out to be a late press
    } else {
      g_hist.push_front({k, f});
      if (g_hist.size() > kKeep) g_hist.pop_back();
    }
    g_l.on = g_l.judged = true;
    g_l.t = {k, f};
    g_l.judgedAt = cuesound::Now();
    if (g_l.name.empty()) g_l.name = "Hit";
    double press = g.a.on ? g.a.t : g.now;
    if (k == Kind::Ok || k == Kind::Normal || k == Kind::Early || k == Kind::Inside) {
      g_l.stopAt = (hitT - press) * g.scale;
      g_l.before = (int)std::lround((hitT - press) / g.dt);
    } else if (k == Kind::Late) {
      g_l.stopAt = -f * g.dt * g.scale;
    }
    if (k != Kind::Hit && !g_l.stop) g_l.stop = cuesound::Now();
    l = g_l;
  }
  static const char* const kN[] = {"OK", "NORMAL", "EARLY", "LATE", "HIT", "INSIDE"};
  char ev[160] = "no evade";
  if (g.a.on)
    snprintf(ev, sizeof ev, "evade %.1f ms before the hit, window %.0f ms, demon %d, predicted then %+.1f ms off", (hitT - g.a.t) * 1000,
             g.a.window * 1000, g.a.demon, g.a.predicted < 1e8 ? (g.a.predicted - hitT) * 1000 : 0.0);
  LOG("evadetiming: %s %df (%s) '%s' how %s | %s | frame %.2f ms | bar %+.1f ms off", kN[(int)k], f, why, l.name.c_str(), g.cur.how, ev,
      g.dt * 1000, g.cur.key ? (g.curHit - hitT) * 1000 : 0.0);
  cuesound::Cancel();
}

// The attack that touches the player or his double now: remember when in the attack that was. by: the objects behind it
// (actor of the contact, or the object whose event it happened in).
void LearnContact(std::initializer_list<uintptr_t> by) {
  bool own = false;  // by a strike of its own
  if (g.volStep == g.step && g.volProc && ue3::IsObject(g.volProc)) {
    auto it = g.strikes.find(g.volProc);
    uintptr_t def = GetObj(g.volProc, "m_Def");
    if (it != g.strikes.end() && def) Learn("S:" + IdOf(def), (float)(g.now - it->second)), own = true;
  }
  uintptr_t pawn = 0;
  bool area = false, script = false;
  for (uintptr_t m : by) {
    if (!m || !ue3::IsObject(m)) continue;
    uint32_t f = Flags(m);
    if (f & kMover)
      if (auto it = g.movers.find(m); it != g.movers.end()) Learn("M:" + ue3::ClassNameOf(m), it->second.dist), own = true;
    if (f & kExplosion) area = true, pawn = GetObj(m, "m_Originator");
    if (f & kPain) script = true;
    if (!pawn && game::FieldOf(m, "m_Timeline").ok()) pawn = m;
  }
  if (own) return;
  std::vector<uintptr_t> pawns;
  if (script) pawns = game::Pawns();
  else if (pawn && ue3::IsObject(pawn)) pawns = {pawn};
  for (uintptr_t p : pawns) {
    uintptr_t tl = game::FieldOf(p, "m_Timeline").ok() ? GetObj(p, "m_Timeline") : 0;
    if (!tl) continue;
    for (uintptr_t act : Array(tl, "m_Actions"))
      if (Flags(act) & kAttack) {
        std::string n = game::GetName(act, "m_DescriptiveName");
        float t = GetFloat(act, "m_RunTime");
        if (area)  // DoubleSlam: some places are only reached by its second explosion, the first one is the moment to know
          for (float x : g_learn["A:" + n])
            if (t - x > 0.06f && t - x < 0.25f) return;
        Learn("A:" + n, t, !script);  // script: one moment, it depends on the place
        g_area[n] = area;
        return;
      }
  }
}

bool Evadable(uintptr_t contact) {
  uintptr_t who = GetObj(contact, "OriginatorActor");
  if (!who || who == game::W().pawn) return false;
  if ((Flags(who) & kPain) && !visuals::IsAttackVolume(who)) return false;
  return GetFloat(contact, "DamageAmount") > 0;
}

void OnEvadeStart(uintptr_t act) {
  const game::World& w = game::W();
  if (GetObj(act, "m_OwningPawn") != w.pawn) return;
  uintptr_t par = GetObj(act, "m_PlayerParams"), proxy = GetObj(w.pawn, "m_LastSecondEvadeProxy");
  if (!par && (par = GetObj(act, "m_ParamsDLC")) && ue3::ObjName(par).find("TrickUp") != std::string::npos) return;  // Vergil: leaves no double
  if (!par || !proxy) return;
  Attempt a;
  a.on = true;
  a.step = g.step, a.t = g.now, a.real = cuesound::Now();
  a.window = GetFloat(par, "m_LastSecondEvadeTime");
  a.demon = (Flags(act) & kDemonEvade) != 0;
  if (game::Field f = game::FieldOf(proxy, "m_ContactedIDs"); f.ok()) a.ids = proxy + f.off;
  a.predicted = g.cur.key ? g.curHit : 1e9;
  Loc(w.pawn, a.spot);
  if (uintptr_t cyl = GetObj(proxy, "m_CombatCylinder")) {
    a.r = std::clamp(GetFloat(cyl, "CollisionRadius"), 10.0f, 100.0f);
    a.h = std::clamp(GetFloat(cyl, "CollisionHeight") * 2, 100.0f, 300.0f);
  }
  g.a = a;
  double down = g_down, real = g.dt * g.scale;
  if (g.hitOpen) {  // pressed after the hit
    g.hitOpen = false;
    Judge(Kind::Late, std::max(1, g.step - g.hitStep), g.hitT, "evade after the hit");
    g.a.on = false;
    return;
  }
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_l.on && !g_l.judged) {
    g_l.stop = down > a.real - 0.12 ? down : a.real - real;
    g_l.stopAt = g_l.hit - g_l.stop - real;
  }
}

// The double was hit. The contact goes to it from script to script, no event of its own: seen by its list of contacts,
// right after the event of the attack it happened in (self).
void OnDouble(uintptr_t self) {
  g.a.inTime = true;
  LearnContact({self, g.byStep == g.step ? g.by : 0});
  g.hitStep = g.step;
  g.pastT = g.now;
  Judge(g.a.demon || g_vergil ? Kind::Ok : Kind::Normal, 0, g.now, "the double was hit");
  g.a.on = false;
}

void OnTouch(uintptr_t contact) {
  if (!Evadable(contact)) return;
  uint32_t bits = 0;
  if (game::Field f = game::FieldOf(contact, "WasInvulnerable"); f.ok()) bits = util::ReadOr<uint32_t>(contact + f.off);
  if (bits & (0x8 | 0x40 | 0x80 | 0x100)) return;  // invulnerable, blocked, dodged, shield
  if (g.now - g.pastT < 0.25) return;              // the same attack
  LearnContact({GetObj(contact, "OriginatorMinion"), GetObj(contact, "OriginatorActor")});
  g.hitStep = g.step, g.hitT = g.now, g.hitReal = cuesound::Now();
  g.pastT = g.now;
  if (g.a.on && g.now - g.a.t < 1.0) {
    double over = g.now - (g.a.t + g.a.window);
    if (over <= 0) {  // in time, but it still reached him
      Judge(Kind::Inside, 0, g.now, "still inside the attack");
      g.a.on = false;
      return;
    }
    Judge(Kind::Early, std::max(1, (int)std::ceil(over / g.dt - 0.02)), g.now, "hit after the window");
    g.a.on = false;
    return;
  }
  g.a.on = false;  // an evade of long ago has nothing to do with this hit
  g.hitOpen = true;
  double down = g_down, real = g.dt * g.scale;
  Judge(Kind::Hit, 0, g.now, "no evade");
  if (down > g.hitReal - 2.5 * real) {  // the button is down, the game has not seen it in time
    g.hitOpen = false;
    Judge(Kind::Late, 1, g.now, "pressed on the frame of the hit");
  }
}

// ------------------------------------------------------------------ which hit comes next
struct Item {  // NTActionGraph_Timeline_ScheduledItem
  uintptr_t item;
  float at;
  int repeats, source;
};
void Look(uintptr_t pawn, Vec me, Threat& best) {
  uintptr_t tl = GetObj(pawn, "m_Timeline");
  Vec at{};
  if (!tl || !Loc(pawn, at)) return;
  float dil = GetFloat(pawn, "CustomTimeDilation", 1.0f);
  if (!(dil > 0.001f)) dil = 1;
  bool boss = (Flags(pawn) & kBoss) != 0;
  float dist = Dist(at, me);
  uintptr_t act = 0;
  for (uintptr_t a : Array(tl, "m_Actions"))
    if (Flags(a) & kAttack) act = a;
  std::string name = act ? game::GetName(act, "m_DescriptiveName") : "";
  auto offer = [&](uintptr_t key, double in, const char* how) {
    in /= dil;
    if (in < -0.05 || in > kSeen || in >= best.in) return;
    auto ar = g_area.find(name);
    best = {key, name.empty() ? "Attack" : Pretty(name), in, how, ar != g_area.end() && ar->second};
  };
  if (!boss && dist > 1500) return;
  if (act && !boss)
    if (uintptr_t t = GetObj(act, "m_PrimaryTarget"); t && t != game::W().pawn) return;
  bool own = false;
  static int impact = ue3::FindNameIndex("Impact");
  if (impact < 0) impact = ue3::FindNameIndex("Impact");  // not loaded yet
  float cur = GetFloat(tl, "m_CurrentTime");
  game::Field f = game::FieldOf(tl, "m_ScheduledItems");
  ue3::TArrayRaw l{};
  if (f.ok() && util::Read(tl + f.off, l) && l.num > 0 && l.num < 200 && l.data)
    for (int i = 0; i < l.num; ++i) {
      Item it;
      if (!util::Read(l.data + i * sizeof(Item), it)) break;
      uintptr_t obj = util::ReadOr<uintptr_t>(it.item + 0xC);
      if (act && !(obj && ue3::IsObject(obj)) && impact >= 0 && util::ReadOr<int>(it.item + 4, -1) == impact) {  // Pathos' shot: no projectile
        own = true;
        offer(act + 1, it.at - cur - g.dt * 0.75, "shot");
        continue;
      }
      if (!obj || !ue3::IsObject(obj)) continue;
      uint32_t fl = Flags(obj);
      if (fl & kStartCmd) obj = GetObj(obj, "m_Process"), fl = obj ? Flags(obj) : 0;
      int type = util::ReadOr<uint8_t>(it.item + 0x30);
      if ((fl & kStrike) && type != 6 && type != 8) {
        uintptr_t def = GetObj(obj, "m_Def");
        own = true;
        offer(obj, it.at - cur + (def ? Learned("S:" + IdOf(def), 0) : 0) - g.dt * 0.75, "strike");
      } else if (fl & kExplCmd) {
        uintptr_t par = GetObj(obj, "m_Parameters");
        own = true;
        offer(obj, it.at - cur + (par ? Learned("E:" + IdOf(par), 0) : 0) - g.dt * 0.75, "explosion");
      }
    }
  for (uintptr_t p : Array(tl, "m_Processes"))
    if (Flags(p) & kStrike) {
      own = true;
      auto it = g.strikes.find(p);
      uintptr_t def = GetObj(p, "m_Def");
      if (it != g.strikes.end() && def) offer(p, (Learned("S:" + IdOf(def), (float)g.dt) - (g.now - it->second)), "strike");
    }
  if (!own && act)
    if (auto it = g_learn.find("A:" + name); it != g_learn.end())
      for (float r : it->second) offer(act + (int)(r * 10), r - GetFloat(act, "m_RunTime") - g.dt * 0.5, "learned");  // the hit falls on a step: half of one on average
}

// Boss attacks of the level script: pain volumes riding on a moving object (Mundus' arm). Switched on by the script;
// kept for the whole map, a loaded state may be in the middle of one.
std::set<uintptr_t> g_vols;
bool VolumeOn(uintptr_t v) { return game::Alive(v) && GetBool(v, "bEnabled") && GetBool(v, "bCollideActors"); }
float BodyDistance(uintptr_t v, Vec feet, float r, const float* at = nullptr) {
  float d = FLT_MAX;
  for (float z : {40.0f, 90.0f, 140.0f}) d = std::min(d, visuals::VolumeDistance(v, {feet.x, feet.y, feet.z + z}, at) - r);
  return d;
}
// The object it rides on moves the same way every time (a matinee): its way is remembered once, by the time in the attack.
// From then on the moment it gets to the player is known for any place he stands in.
struct Way {
  uintptr_t vol = 0;
  std::map<int, std::array<float, 16>> at;  // ms in the attack -> place
};
std::map<std::string, Way> g_ways;  // attack name; cleared with the map
constexpr int kWayStep = 6;         // ms
bool BossAttack(std::string& name, float& time) {
  for (uintptr_t p : game::Pawns()) {
    if (!(Flags(p) & kBoss)) continue;
    if (uintptr_t tl = GetObj(p, "m_Timeline"))
      for (uintptr_t a : Array(tl, "m_Actions"))
        if (Flags(a) & kAttack) {
          name = game::GetName(a, "m_DescriptiveName");
          time = GetFloat(a, "m_RunTime");
          return true;
        }
  }
  return false;
}
void LookVolumes(Vec me, Threat& best) {
  std::string name;
  float time = 0;
  if (g_vols.empty() || !BossAttack(name, time)) return;
  int ms = (int)(time * 1000);
  for (uintptr_t v : g_vols) {
    if (!VolumeOn(v)) continue;
    std::array<float, 16> m;
    if (!visuals::VolumePlace(v, m.data())) continue;
    Way& w = g_ways[name];
    if (w.vol != v) w = {}, w.vol = v;
    auto it = w.at.lower_bound(ms - kWayStep);
    if (it == w.at.end() || it->first > ms + kWayStep) w.at[ms] = m;
  }
  auto it = g_ways.find(name);
  // the first time it is only being recorded
  if (it == g_ways.end() || it->second.at.size() < 20 || it->second.at.rbegin()->first < ms + 100 || !game::Alive(it->second.vol)) return;
  if (best.key && std::string(best.how) == "learned") best = {};  // that moment was for another place
  double in = 1e9;
  for (auto a = it->second.at.lower_bound(ms); a != it->second.at.end(); ++a)
    if (BodyDistance(it->second.vol, me, 34, a->second.data()) <= 0) {
      if (a == it->second.at.lower_bound(ms)) return;  // he is in it already
      in = (a->first - ms) / 1000.0 - g.dt;  // seen one step after it got there
      break;
    }
  if (in > kSeen || in >= best.in) return;
  best = {it->second.vol, Pretty(name), in, "way"};
}

void LookAll(Threat& best) {
  const game::World& w = game::W();
  Vec me{};
  if (!Loc(w.pawn, me)) return;
  for (uintptr_t p : game::Pawns())
    if (p != w.pawn) Look(p, me, best);
  LookVolumes(me, best);
  Vec chest{me.x, me.y, me.z + 90};
  for (auto it = g.movers.begin(); it != g.movers.end();) {
    uintptr_t m = it->first;
    Vec at{};
    if (!game::Alive(m) || GetBool(m, "bDeleteMe") || !Loc(m, at)) {
      it = g.movers.erase(it);
      continue;
    }
    Mover& v = it->second;
    float d = Dist(at, chest), moved = Dist(at, v.last);
    float closing = v.dist > 0 ? (float)((v.dist - d) / g.dt) : 0;
    v.closing += (closing - v.closing) * 0.5f;
    bool towards = v.closing > 200 && v.closing > 0.75f * moved / (float)g.dt;
    v.dist = d, v.last = at;
    ++it;
    if (v.dante || !towards) continue;
    if ((Flags(m) & kDebris) && GetObj(m, "m_AttackTarget") != w.pawn) continue;
    double in = (d - Learned("M:" + ue3::ClassNameOf(m), 90)) / v.closing;
    if (in < -0.05 || in > kSeen || in >= best.in) continue;
    best = {m, (Flags(m) & kDebris) ? "Thrown debris" : "Projectile", in, "flying"};
  }
}

// Two quiet ticks and a beep on the middle of the green window (at its start for an area hit).
void Count(double hit, float volume, bool area) {
  cuesound::Cancel();
  double real = g.dt * g.scale, mid = hit - WindowT() * g.scale * (area ? 0.93 : 0.5) - real, now = cuesound::Now();
  if (volume <= 0) return;
  for (int i = 2; i >= 0; --i) {
    double at = mid - i * 0.25;
    if (at > now + 0.02) cuesound::Play(i ? cuesound::kTick : cuesound::kDing, at, volume);
  }
}

// The game keeps the object of a strike after its end and says nothing: it runs while it is in the list of its pawn.
bool StrikeRuns(uintptr_t proc, double age) {
  if (age > 5 || !game::Alive(proc)) return false;
  if (age < g.dt * 1.5) return true;  // one of a single step is gone from the list before it is looked at
  uintptr_t owner = GetObj(proc, "m_OwningPawn"), tl = owner ? GetObj(owner, "m_Timeline") : 0;
  if (!tl) return false;
  for (uintptr_t p : Array(tl, "m_Processes"))
    if (p == proc) return true;
  return false;
}

void OnTick(float dt) {
  const game::World& w = game::W();
  if (!g_active || g.gen != w.gen || !w.pawn || !ue3::IsObject(w.pawn)) return;
  ++g.step;
  g.now += dt;
  if (dt < 0.1f) g.dts.push_back(dt);
  if (g.dts.size() > 60) g.dts.pop_front();
  std::vector<float> s(g.dts.begin(), g.dts.end());
  std::nth_element(s.begin(), s.begin() + s.size() / 2, s.end());
  if (!s.empty()) g.dt = s[s.size() / 2];
  float td = GetFloat(w.world, "TimeDilation", 1.0f);
  g.scale = td > 0.001f ? 1 / td : 1;
  for (auto it = g.strikes.begin(); it != g.strikes.end();)
    it = StrikeRuns(it->first, g.now - it->second) ? std::next(it) : g.strikes.erase(it);

  // too early: does the attack get to where he stood? (the double itself is back with him by then)
  if (g.a.on) {
    double end = g.a.t + g.a.window;
    if (g.now > end)
      for (auto& [proc, t0] : g.strikes) {
        uintptr_t owner = GetObj(proc, "m_OwningPawn");
        if (!owner || owner == w.pawn || !GetBool(proc, "m_Running", true)) continue;
        if (!visuals::StrikeReaches(proc, g.a.spot, g.a.r, g.a.h)) continue;
        g.hitStep = g.step;
        g.pastT = g.now;
        // seen on the step after it: the state is the one the last step left
        double hit = g.now - dt;
        if (hit <= end) break;
        Judge(Kind::Early, std::max(1, (int)std::ceil((hit - end) / g.dt - 0.02)), hit, "the strike got there later");
        g.a.on = false;
        break;
      }
    if (g.a.on && g.now > end)
      for (uintptr_t v : g_vols)
        if (VolumeOn(v) && BodyDistance(v, g.a.spot, g.a.r) <= 0) {
          g.hitStep = g.step, g.pastT = g.now;
          Judge(Kind::Early, std::max(1, (int)std::ceil((g.now - end) / g.dt - 0.02)), g.now, "the moving attack got there later");
          g.a.on = false;
          break;
        }
    if (g.a.on && g.a.predicted < 1e8 && g.now > g.a.predicted + 0.05 && g.now > end + 0.05 && g.a.predicted > end) {
      // nothing touched the place itself (he took a homing attack with him, or it stopped): by the prediction
      Judge(Kind::Early, std::max(1, (int)std::ceil((g.a.predicted - end) / g.dt - 0.02)), g.a.predicted, "by the prediction");
      g.a.on = false;
    } else if (g.a.on && g.now > g.a.t + 1.5) {
      g.a.on = false;  // nothing came: not a try
      std::lock_guard<std::mutex> lk(g_mu);
      if (!g_l.judged) g_l = {};
    }
  }
  if (g.hitOpen) {
    double down = g_down, real = g.dt * g.scale;
    if (down > g.hitReal - 2.5 * real) {
      g.hitOpen = false;
      Judge(Kind::Late, std::max(1, (int)std::ceil((down + real - g.hitReal) / real)), g.hitT, "button after the hit");
    } else if (cuesound::Now() - g.hitReal > 0.5) {
      g.hitOpen = false;
    }
  }

  Threat best;
  LookAll(best);
  if (g.now - g.pastT < 0.12 && best.in < 0.05) best = {};  // the one that has just landed
  float volume;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    volume = g_opt.sound;
    g_real = g.dt * g.scale;
    double real = cuesound::Now();
    bool busy = g_l.on && (g_l.judged ? real - g_l.judgedAt < 0.8 && best.in > 0.35 : g_l.stop > 0);
    if (!busy) {
      if (best.key && best.in * g.scale < kBar + 0.5) {
        double hit = real + best.in * g.scale;
        bool same = g_l.on && !g_l.judged && best.key == g.cur.key;
        g_winShow = WindowT() * g.scale;
        if (!same) g_l = {}, g_l.on = true, g_l.hit = hit;
        else g_l.hit += (hit - g_l.hit) * (std::fabs(hit - g_l.hit) > 0.03 ? 1.0 : 0.2);
        g_l.name = best.name;
        g_l.area = best.area;
        g_l.window = WindowT() * g.scale;
      } else if (g_l.on && !g_l.judged && real > g_l.hit + 0.25) {
        g_l = {};  // it missed him
      }
    }
  }
  g.cur = best;
  g.curHit = g.now + best.in;
  if (best.key) {
    double hit = cuesound::Now() + best.in * g.scale;
    if (std::fabs(hit - g.cueFor) > 0.03) g.cueFor = hit, Count(hit, volume, best.area);
  }
  StandTick();
}

class Timing : public features::Feature {
 public:
  Timing() {
    id = "evade_timing";
    name = "Demon evade timing";
    group = features::Group::Visuals;
    help = "A bar counts down to the next hit. Press Demon + Evade while it is in the green: that is a Demon Evade.";
  }
  bool Enable(const features::Ctx&) override {
    g_on = true;
    static bool started = false;
    if (!started) started = true, std::thread(Watch).detach();
    return true;
  }
  void Disable() override { g_on = false; }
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
          new TimingAction("evade_timing_clear", "Clear demon evade tries", "Empties the list of tries.", [] { Clear(); }),
          new TimingAction("evade_timing_reset_position", "Reset demon evade position",
                           "Puts the evade bar back to its place. Drag it anywhere while the menu is open.",
                           [] { ResetPosition(); })};
}

void OnFrame(const game::World& w) {
  bool on = g_on && w.mission && w.pawn;
  g_active = on;
  float volume;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    volume = g_opt.sound;
  }
  cuesound::Want(on && volume > 0, 1);
  game::Field clock = on ? game::FieldOf(w.world, "TimeSeconds") : game::Field{};
  engine::SetTick(clock.ok() ? w.world + clock.off : 0, &OnTick);
  if (!on || g.gen != w.gen) {  // off, or another world / a save state loaded: forget the attack, keep the tries
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_l.on) g_l = {}, cuesound::Cancel();
    int step = g.step;
    g = {};
    g.step = step;
    g.gen = w.gen;
    static std::string map;
    if (map != w.map) map = w.map, g_vols.clear(), g_ways.clear();
    return;
  }
  static uintptr_t cls = 0;
  if (uintptr_t c = ue3::ObjClass(w.pawn); c != cls) cls = c, g_vergil = ue3::IsA(w.pawn, "DVPawn_Vergil"), g_winShow = WindowT();
  static int keysIn = 0;
  if (--keysIn <= 0) {
    inputdisp::Bound b;
    if (inputdisp::Evade1Keys(w, b)) g_vk[0] = b.vk, g_pad[0] = b.pad;
    if (inputdisp::Evade2Keys(w, b)) g_vk[1] = b.vk, g_pad[1] = b.pad;
    keysIn = 120;
  }
}

bool WantsEvents() { return g_active; }

void OnEvent(uintptr_t self, uintptr_t fn, void* parms, bool after) {
  if (!g_active || g.gen != game::W().gen || !g_n.Ok()) return;
  int n = ue3::ObjNameIndex(fn);
  if (!after) {
    if ((n == g_n.tick || n == g_n.touch) && (Flags(self) & (kPain | kExplosion | kMover))) g.by = self, g.byStep = g.step;
    if (n == g_n.onStart) {
      if (Flags(self) & kEvade) OnEvadeStart(self);
    } else if (n == g_n.started) {
      if ((Flags(self) & kStrike) && GetObj(self, "m_OwningPawn") != game::W().pawn) g.strikes[self] = g.now;
    } else if (n == g_n.contacted && parms) {
      g.volStep = g.step;
      g.volProc = *reinterpret_cast<const uintptr_t*>((const uint8_t*)parms + 0x10);
    } else if ((n == g_n.toggle || n == g_n.touch) && (Flags(self) & kPain)) {
      if (visuals::IsAttackVolume(self)) g_vols.insert(self);
    } else if (n == g_n.tick && (Flags(self) & kMover) && !g.movers.count(self)) {
      Mover m;
      m.born = g.now;
      for (const char* o : {"m_NTPawnOwner", "m_PawnOwner", "m_OwnerPawn", "m_OwningPawn", "Instigator", "Owner"})
        if (game::FieldOf(self, o).ok() && GetObj(self, o) == game::W().pawn) m.dante = true;
      g.movers[self] = m;
    }
    return;
  }
  if (g.a.on && g.a.ids && util::ReadOr<int>(g.a.ids + 4) > 0) OnDouble(self);
  if (n == g_n.internal && parms && GetObj(self, "Owner") == game::W().pawn) {
    uintptr_t c = *reinterpret_cast<const uintptr_t*>(parms);
    if (ue3::IsObject(c)) OnTouch(c);
  } else if (n == g_n.tick && g.a.on && (Flags(self) & kExplosion) && g.now > g.a.t + g.a.window && GetBool(self, "m_Running")) {
    Vec at{};
    float r = GetFloat(self, "m_CurrentRadius");
    if (Loc(self, at) && Dist(at, g.a.spot) <= r + g.a.r && GetObj(self, "m_Originator") != game::W().pawn) {
      g.hitStep = g.step, g.pastT = g.now;
      Judge(Kind::Early, std::max(1, (int)std::ceil((g.now - g.a.t - g.a.window) / g.dt - 0.02)), g.now, "the explosion came later");
      g.a.on = false;
    }
  }
}

// ------------------------------------------------------------------ drawing (render thread)
namespace {
constexpr ImU32 kGreen = IM_COL32(0x5F, 0xD3, 0x8A, 255), kRed = IM_COL32(0xFF, 0x5A, 0x5F, 255),
                kYellow = IM_COL32(0xF2, 0xC1, 0x4E, 255), kWhite = IM_COL32(255, 255, 255, 255),
                kGrey = IM_COL32(0xBE, 0xBE, 0xBE, 255);

std::string Text(const Try& t) {
  char b[32];
  switch (t.k) {
    case Kind::Ok: return g_vergil ? "Evaded in time!" : "Demon Evade!";
    case Kind::Normal: return "In time, but not Demon";
    case Kind::Inside: return "Hit: still too close";
    case Kind::Early: snprintf(b, sizeof b, "Early %df", t.f); return b;
    case Kind::Late: snprintf(b, sizeof b, "Late %df", t.f); return b;
    default: return "Hit";
  }
}
ImU32 ColorOf(Kind k) { return k == Kind::Ok ? kGreen : k == Kind::Normal ? kYellow : kRed; }
}  // namespace

void Draw(bool menuOpen) {
  if (!g_active) return;
  Live l;
  Options o;
  std::vector<Try> hist;
  double real, win;
  int okN = 0, all = 0;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    l = g_l, o = g_opt, real = g_real, win = g_winShow;
    for (const Try& x : g_hist) {
      if (all >= o.history) break;
      hist.push_back(x);
      ++all, okN += x.k == Kind::Ok;
    }
  }
  ImVec2 ds = ImGui::GetIO().DisplaySize;
  if (ds.x <= 0 || ds.y <= 0) return;
  const float sc = ui::Screen() * ui::kBoost * std::clamp(o.size, 0.5f, 2.0f);
  auto P = [&](float css) { return css * sc; };
  const float pad = P(8), small = P(11), big = P(17), barH = P(18),
              W = std::min(ds.x, std::max(P(330), ds.x * std::clamp(o.width, 0.3f, 1.0f)));
  const float yBar = pad + small + P(5), yMarks = yBar + barH + P(3), yRes = yMarks + small + P(6), yHist = yRes + big + P(6),
              yEnd = yHist + small + P(4);
  ImVec2 size(W, yEnd + pad);
  static bool held = false;
  if (!held || g_replace) {
    g_replace = false;
    // default: right above a boss' HP bar (its middle is a bit right of the screen's, his face at its left end)
    ImVec2 pos = g_x >= 0 ? ImVec2(g_x * ds.x, g_y * ds.y)
                          : ImVec2(std::min(ds.x * 0.553f - W * 0.5f, ds.x - W), ds.y * 0.795f - size.y);
    if (g_x < 0 && pos.x < ds.x * 0.325f) pos = ImVec2(std::max(0.0f, pos.x), ds.y * 0.765f - size.y);  // wide: above the face too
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
  bool open = ImGui::Begin("##EvadeTiming", nullptr, fl);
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
      if (align == 1) x -= wd;
      else if (align == 2) x -= wd * 0.5f;
      x = std::clamp(x, np.x + P(2), std::max(np.x + P(2), np.x + sz.x - P(2) - wd));
      float off = std::max(1.0f, std::round(P(1)));
      ui::Text(dl, f, px, ImVec2(x + off, y + off), IM_COL32(0, 0, 0, 200), s.c_str());
      ui::Text(dl, f, px, ImVec2(x, y), col, s.c_str());
      return wd;
    };
    const float x0 = np.x + pad, x1 = np.x + W - pad, k = (x1 - x0) / (float)(kBar + kAfter);
    auto X = [&](double before) { return x0 + (float)std::clamp(kBar - before, 0.0, kBar + kAfter) * k; };
    char b[96];
    text(x0, np.y + pad, small, l.on ? kWhite : kGrey, l.on ? l.name : "Waiting for an attack");
    snprintf(b, sizeof b, "%.0f FPS: window %d frames", 1 / real, (int)std::floor(win / real + 0.02));
    text(x1, np.y + pad, small, kGrey, b, false, 1);
    // Left = 1 s before the hit. The bar fills up to the hit; it stands still from the press on.
    float y0 = np.y + yBar, y1 = y0 + barH;
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(60, 60, 66, 230), P(2));
    bool show = l.on && (!l.judged || l.t.k != Kind::Hit);
    double e = l.stop > 0 ? l.stopAt : l.hit - cuesound::Now() - real;  // a press counts a frame later
    if (l.judged && l.t.k == Kind::Hit) e = 0;
    if (show && e < kBar) dl->AddRectFilled(ImVec2(x0, y0), ImVec2(X(e), y1), IM_COL32(200, 200, 208, 230), P(2));
    bool lit = show && e <= win && e >= 0;
    dl->AddRectFilled(ImVec2(X(win), y0), ImVec2(X(0), y1), lit ? kGreen : IM_COL32(0x2A, 0x6B, 0x43, 255));
    dl->AddRect(ImVec2(X(win), y0), ImVec2(X(0), y1), kGreen);
    dl->AddRectFilled(ImVec2(X(0) - std::max(1.0f, P(1)), y0 - P(2)), ImVec2(X(0) + std::max(1.0f, P(1)), y1 + P(2)), kRed);
    text((X(win) + X(0)) * 0.5f, np.y + yMarks, small, kGreen, "Evade now", true, 2);
    text(X(0) + P(4), np.y + yMarks, small, kRed, "Hit", true);
    if (l.on && l.stop > 0) {
      float x = X(e);
      ImU32 col = l.judged ? (l.t.k == Kind::Ok ? kWhite : ColorOf(l.t.k)) : kWhite;
      dl->AddLine(ImVec2(x, y0 - P(4)), ImVec2(x, y1 + P(4)), IM_COL32(0, 0, 0, 230), std::max(4.0f, P(4)));
      dl->AddLine(ImVec2(x, y0 - P(3)), ImVec2(x, y1 + P(3)), col, std::max(2.0f, P(2)));
      dl->AddTriangleFilled(ImVec2(x - P(4), y0 - P(6)), ImVec2(x + P(4), y0 - P(6)), ImVec2(x, y0 - P(1)), col);
    }
    if (l.on && l.judged) {
      float wd = text(x0, np.y + yRes, big, ColorOf(l.t.k), Text(l.t), true);
      b[0] = 0;
      if (l.t.k == Kind::Ok) snprintf(b, sizeof b, "%d frames before the hit", l.before);
      else if (l.t.k == Kind::Normal) snprintf(b, sizeof b, "hold Demon when you evade");
      else if (l.t.k == Kind::Inside) snprintf(b, sizeof b, "evade away from it, a bit earlier");
      else if (l.t.k == Kind::Hit) snprintf(b, sizeof b, "no evade");
      if (b[0]) text(x0 + wd + P(10), np.y + yRes + (big - small) * 0.6f, small, kWhite, b);
    } else {
      text(x0, np.y + yRes + (big - small) * 0.5f, small, kGrey,
           l.on && l.area ? "Hits an area: evade away as soon as the green starts"
           : g_vergil ? "Evade when the bar is in the green" : "Hold Demon and evade when the bar is in the green");
    }
    if (all) {
      snprintf(b, sizeof b, "%d/%d  %d%%", okN, all, (int)std::lround(100.0 * okN / all));
      float x = x1 - text(x1, np.y + yHist, small, kWhite, b, true, 1) - P(8);
      for (const Try& h : hist) {
        if (h.k == Kind::Early || h.k == Kind::Late) snprintf(b, sizeof b, "%+d", h.k == Kind::Early ? -h.f : h.f);
        else snprintf(b, sizeof b, "%s", h.k == Kind::Ok || h.k == Kind::Normal ? "OK" : "Hit");
        float cw = ui::Measure(ui::F::Mono, small, b).x + P(6);
        if (x - cw < x0) break;
        text(x - cw, np.y + yHist, small, ColorOf(h.k), b);
        x -= cw;
      }
    } else {
      text(x0, np.y + yHist, small, kGrey, "No tries yet");
    }
    if (menuOpen && ImGui::IsWindowHovered())
      ui::SetHint("Demon evade timing: drag to move (only while the menu is open). The red line is the hit. Below: the last tries, "
                  "how many frames too early (-) or too late (+). A new attack is timed exactly after it has hit once.");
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
  if (g_l.judged) g_l = {};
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
  SetOptions(o);
  g_x = j.value("x", -1.0f);
  g_y = j.value("y", -1.0f);
}
nlohmann::json SaveJson() {
  Options o = GetOptions();
  nlohmann::json j = {{"size", o.size}, {"history", o.history}, {"bg", o.bg}, {"width", o.width}, {"sound", o.sound}};
  if (g_x >= 0) j["x"] = g_x, j["y"] = g_y;
  return j;
}

void Sweep(const std::vector<int>& framesBefore, const std::string& mods) {
  std::lock_guard<std::mutex> lk(g_stMu);
  g_st = {};
  g_st.list = framesBefore;
  g_st.mods = mods;
  g_left = (int)framesBefore.size();
  state::padFakeButtons = 0;
  state::padFake = !framesBefore.empty();
}
int SweepLeft() { return g_left; }
std::string BossAttackNow(float* time) {
  return engine::OnGame<std::string>([time] {
    std::string n;
    BossAttack(n, *time);
    return n;
  });
}

std::vector<std::string> DebugLines() {
  return engine::OnGame<std::vector<std::string>>([] {
    std::vector<std::string> out;
    char b[400];
    std::string h;
    int ok = 0;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      for (const Try& t : g_hist) h += " " + Text(t) + ",", ok += t.k == Kind::Ok;
      snprintf(b, sizeof b, "on %d active %d vergil %d | frame %.2f ms | tries %zu ok %d | newest first:", (int)g_on, (int)g_active,
               (int)g_vergil, g_real * 1000, g_hist.size(), ok);
    }
    out.push_back(b + h);
    snprintf(b, sizeof b, "next: '%s' in %.3f s (%s) | strikes %zu movers %zu | sound: ", g.cur.name.c_str(), g.cur.in < 1e8 ? g.cur.in : -1.0,
             g.cur.how, g.strikes.size(), g.movers.size());
    out.push_back(b + cuesound::Status());
    for (auto& [k, v] : g_learn) {
      std::string s = "learned " + k + ":";
      for (float x : v) snprintf(b, sizeof b, " %.3f", x), s += b;
      out.push_back(s);
    }
    for (auto& [k, w] : g_ways)
      out.push_back("way " + k + ": " + std::to_string(w.at.size()) + " places, " +
                    (w.at.empty() ? "" : std::to_string(w.at.begin()->first) + ".." + std::to_string(w.at.rbegin()->first) + " ms"));
    for (uintptr_t p : game::Pawns()) {
      uintptr_t tl = GetObj(p, "m_Timeline");
      if (!tl) continue;
      snprintf(b, sizeof b, "%s timeline %.3f:", ue3::ObjName(p).c_str(), GetFloat(tl, "m_CurrentTime"));
      std::string s = b;
      for (uintptr_t a : Array(tl, "m_Actions"))
        s += " [" + ue3::ClassNameOf(a) + " " + game::GetName(a, "m_DescriptiveName") + "]";
      game::Field f = game::FieldOf(tl, "m_ScheduledItems");
      ue3::TArrayRaw l{};
      if (f.ok() && util::Read(tl + f.off, l) && l.num > 0 && l.num < 200)
        for (int i = l.num - 1; i >= 0; --i) {
          Item it;
          if (!util::Read(l.data + i * sizeof(Item), it)) break;
          uintptr_t o = util::ReadOr<uintptr_t>(it.item + 0xC);
          snprintf(b, sizeof b, " %.2f:%s", it.at, o && ue3::IsObject(o) ? ue3::ClassNameOf(o).c_str() : ue3::ReadFName(it.item + 4).c_str());
          s += b;
        }
      out.push_back(s.substr(0, 850));
    }
    return out;
  });
}

}  // namespace evadetiming
