#include "trick.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <thread>

#include "cuesound.h"
#include "d3d9_hook.h"
#include "inputdisp.h"
#include "log.h"
#include "state.h"
#include "ue3/engine.h"
#include "ue3/ue3.h"
#include "util.h"

namespace trick {
namespace {

// Offset of a member of a struct property (reflection), -1 = not found.
int Member(uintptr_t obj, const char* prop, const char* member) {
  game::Field f = game::FieldOf(obj, prop);
  if (!f.ok()) return -1;
  uintptr_t st = ue3::PropExtra(f.prop);
  for (uintptr_t c = ue3::StructChildren(st); c; c = ue3::FieldNext(c))
    if (ue3::ObjName(c) == member) return f.off + ue3::PropOffset(c);
  return -1;
}

struct Offsets {
  uintptr_t cls = 0;
  int loc = -1, vel = -1, initPc = -1, curPc = -1, initFc = -1, curFc = -1, vert = -1, startJump = -1, decel = -1,
      vertAccel = -1, floatVel = -1, jumpType = -1, jumpCount = -1, falling = -1;
  void Read(uintptr_t pawn) {
    uintptr_t c = ue3::ObjClass(pawn);
    if (c == cls) return;
    cls = c;
    loc = game::FieldOf(pawn, "Location").off;
    vel = game::FieldOf(pawn, "Velocity").off;
    int in = Member(pawn, "Phys_GravJump", "vPhys_InitialJumpVelocity"),
        cu = Member(pawn, "Phys_GravJump", "vPhys_CurrentJumpVelocity");
    initFc = in, initPc = in < 0 ? -1 : in + 12, curFc = cu, curPc = cu < 0 ? -1 : cu + 12;
    vert = Member(pawn, "Phys_GravJump", "fPhys_VerticalVelocity");
    startJump = Member(pawn, "Phys_GravJump", "bPhys_StartJump");
    decel = Member(pawn, "Phys_Float", "fPhys_DecelerationTime");
    vertAccel = Member(pawn, "Phys_Float", "fPhys_VertAccelTime");
    floatVel = Member(pawn, "Phys_Float", "vPhys_FloatVelocity");
    jumpType = Member(pawn, "Phys_Jump", "ePhys_JumpType");
    jumpCount = Member(pawn, "Phys_Jump", "iPhys_JumpCount");
    falling = Member(pawn, "Phys_Jump", "fPhys_FallingTimer");
    LOG("trick: %s fields: loc %X vel %X init %X cur %X vert %X float %X", ue3::ObjName(c).c_str(), loc, vel, in, cu,
        vert, floatVel);
  }
} g_o;

float F(uintptr_t p, int off) { return off < 0 ? 0 : util::ReadOr<float>(p + off); }
game::Vec V(uintptr_t p, int off) {
  game::Vec v;
  if (off >= 0) util::SafeRead(p + off, &v, sizeof v);
  return v;
}

struct Ev {
  char b;
  double at, hold;
  bool down = false, up = false;
};
struct Sample {
  double t;
  float dt;
  game::Vec loc, vel;
  int nt, dv, acts, up;
  char dash;  // the trick that runs: U up, D down, A dash in the air, G on the ground, 0 none
  std::string extra;
};
enum { kIdle, kWait, kRun, kDone };
std::mutex g_mu;
std::atomic<int> g_st{kIdle};
int g_dev = 0;  // 0 the pretend pad, 1 the real keyboard (SendInput)
bool g_trace = false, g_ms = false;
std::vector<Ev> g_ev;
std::vector<Sample> g_s;
std::string g_result;
int g_still = 0, g_n = 0, g_waited = 0;
float g_stillT = 0;
double g_t = 0;
int g_frozen = 0;
std::atomic<int> g_jitter{0}, g_spike{0}, g_spikeMs{0};
std::atomic<double> g_base{60};
std::atomic<bool> g_phase{false};
std::atomic<double> g_frame{1 / 60.0};
int g_snap = -1;
std::string g_snapName;

void KeyNow(char b, bool down) {
  if (g_dev == 1) {  // never into another window
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    if (pid != GetCurrentProcessId()) return;
  }
  if (g_dev == 0) {
    auto bit = [&](unsigned m) { down ? state::padFakeButtons |= m : state::padFakeButtons &= ~m; };
    switch (b) {
      case 'J': bit(0x1000); break;
      case 'S': bit(0x4000); break;
      case 'M': bit(0x8000); break;
      case 'P': bit(0x2000); break;
      case 'R': bit(0x100); break;
      case 'T': bit(0x200); break;
      case 'A': bit(0x10000); break;
      case 'B': bit(0x20000); break;
      case 'U': state::padFakeLY = down ? 32767 : 0; break;
      case 'D': state::padFakeLY = down ? -32767 : 0; break;
      case 'L': state::padFakeLX = down ? -32767 : 0; break;
      case 'Z': state::padFakeLX = down ? 32767 : 0; break;
    }
    return;
  }
  INPUT in{};
  if (b == 'S' || b == 'M') {
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = b == 'S' ? (down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP)
                             : (down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP);
  } else {
    WORD vk = b == 'J' ? VK_SPACE : b == 'R' ? 'R' : b == 'T' ? VK_LSHIFT : b == 'P' ? 'F' : b == 'A' ? 'Q'
              : b == 'B' ? 'E' : b == 'U' ? 'W' : b == 'D' ? 'S' : b == 'L' ? 'A' : 'D';
    in.type = INPUT_KEYBOARD;
    in.ki.wScan = (WORD)MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    in.ki.dwFlags = KEYEVENTF_SCANCODE | (down ? 0 : KEYEVENTF_KEYUP);
  }
  SendInput(1, &in, sizeof in);
}

void Key(char b, bool down) {
  const bool phase = g_phase && (b == 'R' || b == 'T');
  const int late = g_dev == 1 ? state::testDelayMs.load() : 0;  // the pad has its own delay (input.cpp)
  if (!phase && !late) return KeyNow(b, down);
  static int n = 0;  // evenly over the frame, the same for down and up
  if (down && phase) ++n;
  std::thread([=, wait = phase ? std::fmod(n * 0.618034, 1.0) * g_frame : 0.0] {
    double at = cuesound::Now() + wait;
    while (cuesound::Now() < at) YieldProcessor();
    if (late && (b == 'R' || b == 'T')) state::testKey = down ? 1 : 0;  // "the button itself": the tool sees it now, the game later
    for (double due = at + late / 1000.0; cuesound::Now() < due;) due - cuesound::Now() > 0.003 ? Sleep(1) : YieldProcessor();
    KeyNow(b, down);
  }).detach();
}

std::string Actions(uintptr_t pawn) {
  std::string s;
  uintptr_t tl = game::GetObj(pawn, "m_Timeline");
  if (!tl) return s;
  ue3::TArrayRaw a{};
  game::Field f = game::FieldOf(tl, "m_Actions");
  if (!f.ok() || !util::Read(tl + f.off, a) || a.num <= 0 || a.num > 64) return s;
  for (int i = 0; i < a.num; ++i) {
    uintptr_t o = util::ReadOr<uintptr_t>(a.data + i * 4);
    if (!o || !ue3::IsObject(o)) continue;
    char b[160];
    snprintf(b, sizeof b, "%s[%s %.3f/%.3f] ", ue3::ClassNameOf(o).c_str(), game::GetName(o, "m_DescriptiveName").c_str(),
             game::GetFloat(o, "m_RunTime"), game::GetFloat(o, "m_Duration"));
    s += b;
  }
  return s;
}

void Finish(const char* why) {
  for (Ev& e : g_ev)
    if (e.down && !e.up) Key(e.b, false);
  char b[700];
  if (g_s.empty()) {
    snprintf(b, sizeof b, "FAILED (%s)", why);
  } else {
    float z0 = g_s[0].loc.z, mz = -1e9f, mv = -1e9f;
    double tm = 0, dtSum = 0;
    float md = 0, mh = 0, dEnd = 0, dGround = -1;  // horizontal: farthest, fastest, where it ended, where he was back at the height he jumped from
    int mhAt = -1, dash = -1;
    int mvAt = -1, seen[3] = {-1, -1, -1}, count = 0;
    for (size_t i = 0; i < g_s.size(); ++i) {
      const Sample& s = g_s[i];
      if (s.loc.z - z0 > mz) mz = s.loc.z - z0, tm = s.t;
      if (s.vel.z > mv) mv = s.vel.z, mvAt = (int)i;
      float d = std::hypot(s.loc.x - g_s[0].loc.x, s.loc.y - g_s[0].loc.y), vh = std::hypot(s.vel.x, s.vel.y);
      md = std::max(md, d), dEnd = d;
      if (i > 12 && dGround < 0 && s.loc.z - z0 < 5) dGround = d;
      if (vh > mh) mh = vh, mhAt = (int)i;
      if (dash < 0 && s.dash) dash = (int)i;
      for (int k = 0; k < 3; ++k)
        if (seen[k] < 0 && (s.acts >> k & 1)) seen[k] = (int)i;
      dtSum += s.dt;
      count = std::max(count, s.up);
    }
    auto at = [&](int i, char* o) {
      if (i < 0) snprintf(o, 80, "-");
      else snprintf(o, 80, "f%d t%.1f z%.0f vz%.0f", i, g_s[i].t * 1000, g_s[i].loc.z - z0, g_s[i].vel.z);
    };
    char a[3][80];
    for (int k = 0; k < 3; ++k) at(seen[k], a[k]);
    double dr = seen[1] >= 0 && seen[2] >= 0 ? (g_s[seen[2]].t - g_s[seen[1]].t) * 1000 : -1;
    snprintf(b, sizeof b, "D %.0f level %.0f end %.0f vh %.0f f%d act %c f%d | H %.1f at %.0f ms | vzMax %.0f f%d | J %s | S %s | R %s | S->R %d f %.1f ms | up %d | fps %.1f | %s %zu f",
             md, dGround, dEnd, mh, mhAt, dash < 0 ? '-' : g_s[dash].dash, dash, mz, tm * 1000, mv, mvAt, a[0], a[1], a[2], seen[2] - seen[1], dr, count,
             dtSum > 0 ? (g_s.size() - 1) / dtSum : 0.0, why, g_s.size());
    if (g_trace) {
      wchar_t p[64];
      swprintf(p, 64, L"DmCPT_dumps\\vtrace_%03d.csv", ++g_n);
      CreateDirectoryW(util::InExeDir(L"DmCPT_dumps").c_str(), nullptr);
      if (FILE* f = _wfopen(util::InExeDir(p).c_str(), L"w")) {
        fprintf(f, "f;ms;dt;x;y;z;vx;vy;vz;nt;dv;acts;up;start;init;cur;vert;decel;vacc;floatZ;jtype;jcount;fall;actions\n");
        for (size_t i = 0; i < g_s.size(); ++i) {
          const Sample& s = g_s[i];
          fprintf(f, "%zu;%.1f;%.4f;%.1f;%.1f;%.1f;%.0f;%.0f;%.0f;%d;%d;%d;%d;%s\n", i, s.t * 1000, s.dt, s.loc.x, s.loc.y,
                  s.loc.z - z0, s.vel.x, s.vel.y, s.vel.z, s.nt, s.dv, s.acts, s.up, s.extra.c_str());
        }
        fclose(f);
      }
      char n[24];
      snprintf(n, sizeof n, " | trace %03d", g_n);
      strcat_s(b, n);
    }
  }
  std::lock_guard<std::mutex> lk(g_mu);
  g_result = b;
  g_st = kDone;
}

}  // namespace

void SnapAt(int frame, const std::string& name) { g_snapName = name, g_snap = frame; }
void SetDevice(int d) { g_dev = d; }
void SetTrace(bool on) { g_trace = on; }
void SetFrames(double fps, int us, int spike, int spikeMs) { g_jitter = 0, g_base = fps, g_spike = spike, g_spikeMs = spikeMs, g_jitter = us; }
void SetPhase(bool on) { g_phase = on; }

// Uneven frames: waits inside the step of the game. (By pictures it did not work: the game made two short steps per picture.)
static void UnevenStep(float) {
  static double next = 0;
  int us = g_jitter;
  if (!us) return;
  while (cuesound::Now() < next) YieldProcessor();
  next = cuesound::Now() + 1 / g_base + (rand() % (2 * us + 1) - us) * 1e-6 + (g_spike && rand() % 100 < g_spike ? g_spikeMs * 1e-3 : 0);
}

void OnFrame(const game::World& w) {
  game::Field clock = g_jitter ? game::FieldOf(w.world, "TimeSeconds") : game::Field{};
  engine::SetTick(clock.ok() ? w.world + clock.off : 0, &UnevenStep);
  if (w.gameDt > 0) g_frame = w.gameDt;
  int st = g_st;
  if (st != kWait && st != kRun) return;
  if (!w.mission || !w.pawn) {
    if (++g_waited > 3000) Finish("no mission");
    return;
  }
  uintptr_t p = w.pawn;
  g_o.Read(p);
  int nt = game::GetByte(p, "NTPhysics");
  game::Vec vel = V(p, g_o.vel);
  inputdisp::Buttons bt;
  inputdisp::ReadButtons(w, bt);
  int acts = (bt.jump ? 1 : 0) | (bt.shoot ? 2 : 0) | (bt.evade2 ? 4 : 0) | (bt.evade1 ? 8 : 0);
  if (st == kWait) {
    if (w.gameDt <= 0) {  // the world stands still (paused): inputs would be lost
      if (++g_frozen == 30) {
        uintptr_t ps = w.world ? game::GetObj(w.world, "Pauser") : 0;
        DWORD pid = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &pid);
        LOG("trick: world time stands still - Pauser %s, game in front %d, menu %d", ps ? ue3::ObjName(ps).c_str() : "none",
            pid == GetCurrentProcessId(), (int)state::menuOpen);
      }
      if (g_frozen > 2) g_stillT = 0;
    } else {
      g_frozen = 0;
    }
    bool still = nt == 1 && std::fabs(vel.x) + std::fabs(vel.y) + std::fabs(vel.z) < 1 && !acts;
    g_stillT = still ? g_stillT + w.realDt : 0;
    if (++g_waited > 20000) return Finish("never stood still");
    if (g_stillT < 0.3f || w.gameDt <= 0) return;
    g_t = 0;
    g_s.clear();
    g_st = kRun;
  } else {
    g_t += w.gameDt;
    g_frozen = w.gameDt <= 0 ? g_frozen + 1 : 0;
    if (g_frozen > 5) return Finish("INVALID: paused");
  }
  Sample s{g_t, w.gameDt, V(p, g_o.loc), vel, nt, game::GetByte(p, "DVJumpPhysics"), acts, game::GetInt(p, "m_TrickUpCount"), 0, ""};
  {
    std::string a = Actions(p);
    s.dash = a.find("TrickUp") != std::string::npos ? 'U' : a.find("TrickDown") != std::string::npos ? 'D'
             : a.find("MovingAerial") != std::string::npos ? 'A' : a.find("TeleportEvade") != std::string::npos ? 'G' : 0;
  }
  if (g_trace) {
    char b[256];
    snprintf(b, sizeof b, "%d;%.0f;%.0f;%.0f;%.3f;%.3f;%.0f;%d;%d;%.3f;", util::ReadOr<int>(p + g_o.startJump) & 1,
             V(p, g_o.initPc).z, V(p, g_o.curPc).z, F(p, g_o.vert), F(p, g_o.decel), F(p, g_o.vertAccel),
             V(p, g_o.floatVel).z, util::ReadOr<uint8_t>(p + g_o.jumpType), util::ReadOr<int>(p + g_o.jumpCount),
             F(p, g_o.falling));
    s.extra = b + Actions(p);
  }
  g_s.push_back(s);
  if (g_snap >= 0 && (int)g_s.size() - 1 >= g_snap) {
    g_snap = -1;
    std::wstring dir = util::InExeDir(L"DmCPT_dumps\\");
    CreateDirectoryW(dir.c_str(), nullptr);
    std::thread([p = dir + util::Utf8ToWide(g_snapName) + L".bmp"] { d3d9hook::Screenshot(p); }).detach();
  }
  double now = g_ms ? g_t * 1000 : (double)(g_s.size() - 1);
  bool left = false;
  for (Ev& e : g_ev) {
    if (!e.down && now >= e.at - 1e-6) Key(e.b, true), e.down = true, e.at = now;
    else if (e.down && !e.up && now >= e.at + e.hold - 1e-6) Key(e.b, false), e.up = true;
    if (!e.up) left = true;
  }
  if (!left && g_s.size() > 20) {
    bool ground = true;
    for (size_t i = g_s.size() - 8; i < g_s.size(); ++i) ground = ground && g_s[i].nt == 1;
    if (ground) return Finish("landed");
  }
  if (!left && g_s.size() > 30 && s.loc.z - g_s[0].loc.z < -80) return Finish("fell");
  if (g_t > 12) Finish("timeout 12 s");
}

std::string Try1(const std::string& spec) {
  if (g_st != kIdle) return "busy";
  std::vector<Ev> ev;
  bool ms = false;
  size_t i = 0;
  while (i < spec.size()) {
    size_t j = spec.find(' ', i);
    if (j == std::string::npos) j = spec.size();
    std::string t = spec.substr(i, j - i);
    i = j + 1;
    if (t == "ms") ms = true;
    size_t a = t.find('@'), c = t.find(':');
    if (a == 1 && c != std::string::npos) ev.push_back({t[0], atof(t.c_str() + 2), atof(t.c_str() + c + 1)});
  }
  if (ev.empty()) return "no inputs";
  g_ev = ev;
  g_ms = ms;
  g_waited = 0;
  g_stillT = 0;
  g_s.clear();
  state::padFake = g_dev == 0;
  g_st = kWait;
  for (int k = 0; k < 4000 && g_st != kDone; ++k) Sleep(10);
  std::string r;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    r = g_st == kDone ? g_result : "no answer from the game thread";
  }
  g_st = kIdle;
  return r;
}

std::string Try(const std::string& spec) {
  std::string r;
  for (int i = 0; i < 4; ++i) {
    r = Try1(spec);
    if (r.find("INVALID") == std::string::npos) break;
  }
  return r;
}

}  // namespace trick
