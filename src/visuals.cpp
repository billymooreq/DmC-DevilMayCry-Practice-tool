// Visuals: collision wireframes over the picture. Research: research/visuals.md.
#include "visuals.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

#include "enemies.h"
#include "imgui.h"
#include "log.h"
#include "ue3/engine.h"
#include "ue3/ue3.h"
#include "ui.h"
#include "util.h"

namespace visuals {
namespace {

using game::GetBool;
using game::GetFloat;
using game::GetInt;
using game::GetObj;
using game::Vec;

constexpr float kPi = 3.14159265f;
constexpr float kUnrealToRad = 6.2831853f / 65536.0f;

// ------------------------------------------------------------------ math (UE3: X forward, Y right, Z up)
Vec operator+(Vec a, Vec b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec operator-(Vec a, Vec b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec operator*(Vec a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float Dot(Vec a, Vec b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec Cross(Vec a, Vec b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float Len(Vec a) { return std::sqrt(Dot(a, a)); }
Vec Norm(Vec a) {
  float l = Len(a);
  return l > 1e-6f ? a * (1.0f / l) : Vec{1, 0, 0};
}

// Affine transform as rows (UE3 row vectors): p -> o + x*p.x + y*p.y + z*p.z. Axes may carry scale.
struct Xf {
  Vec x{1, 0, 0}, y{0, 1, 0}, z{0, 0, 1}, o{};
  Vec P(Vec p) const { return o + x * p.x + y * p.y + z * p.z; }
  Vec D(Vec p) const { return x * p.x + y * p.y + z * p.z; }
};
Xf Then(const Xf& a, const Xf& b) {  // a first, then b
  Xf r;
  r.x = b.D(a.x);
  r.y = b.D(a.y);
  r.z = b.D(a.z);
  r.o = b.P(a.o);
  return r;
}
// FRotationMatrix
Xf FromRot(const int rot[3], Vec o = {}) {
  float sp = std::sin(rot[0] * kUnrealToRad), cp = std::cos(rot[0] * kUnrealToRad);
  float sy = std::sin(rot[1] * kUnrealToRad), cy = std::cos(rot[1] * kUnrealToRad);
  float sr = std::sin(rot[2] * kUnrealToRad), cr = std::cos(rot[2] * kUnrealToRad);
  Xf t;
  t.x = {cp * cy, cp * sy, sp};
  t.y = {sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp};
  t.z = {-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp};
  t.o = o;
  return t;
}
// FQuatRotationTranslationMatrix, rows scaled (BoneAtom)
Xf FromQuat(const float q[4], Vec o, float s) {
  float x2 = q[0] + q[0], y2 = q[1] + q[1], z2 = q[2] + q[2];
  float xx = q[0] * x2, xy = q[0] * y2, xz = q[0] * z2, yy = q[1] * y2, yz = q[1] * z2, zz = q[2] * z2;
  float wx = q[3] * x2, wy = q[3] * y2, wz = q[3] * z2;
  Xf t;
  t.x = Vec{1 - (yy + zz), xy + wz, xz - wy} * s;
  t.y = Vec{xy - wz, 1 - (xx + zz), yz + wx} * s;
  t.z = Vec{xz + wy, yz - wx, 1 - (xx + yy)} * s;
  t.o = o;
  return t;
}
Xf FromMatrix(const float m[16]) {
  Xf t;
  t.x = {m[0], m[1], m[2]};
  t.y = {m[4], m[5], m[6]};
  t.z = {m[8], m[9], m[10]};
  t.o = {m[12], m[13], m[14]};
  return t;
}

// ------------------------------------------------------------------ frame data
struct Line {
  Vec a, b;
  uint32_t col;
  bool occlude = false;  // hidden behind the level's geometry when the scene depth is available
  uint32_t group = 0;    // lines of one trigger: its label is shown while any of them is visible
};
struct Label {
  Vec p;
  uint32_t col;
  std::string text;
  uint32_t group = 0;  // hidden while all lines of this group are hidden behind walls
};
struct Frame {
  bool valid = false;
  ULONGLONG at = 0;  // real time it was collected
  game::Pov cam;
  std::vector<Line> lines;
  std::vector<Label> labels;
};

uint32_t Rgba(int r, int g, int b, int a = 255) { return IM_COL32(r, g, b, a); }
uint32_t WithAlpha(uint32_t col, float a) {
  int alpha = (int)(((col >> IM_COL32_A_SHIFT) & 0xFF) * std::clamp(a, 0.0f, 1.0f));
  return (col & ~IM_COL32_A_MASK) | ((uint32_t)alpha << IM_COL32_A_SHIFT);
}

// Lines in world space, all with one colour.
struct Sink {
  std::vector<Line>* out;
  uint32_t col;
  bool occlude = false;
  uint32_t group = 0;
  void L(Vec a, Vec b) const { out->push_back({a, b, col, occlude, group}); }
};

// Circle (or arc a0..a1) around c in the plane (u, v) of the local space of t.
void Ring(const Sink& s, const Xf& t, Vec c, Vec u, Vec v, float r, int segs, float a0 = 0, float a1 = 2 * kPi) {
  Vec prev = t.P(c + u * (std::cos(a0) * r) + v * (std::sin(a0) * r));
  for (int i = 1; i <= segs; ++i) {
    float a = a0 + (a1 - a0) * i / segs;
    Vec p = t.P(c + u * (std::cos(a) * r) + v * (std::sin(a) * r));
    s.L(prev, p);
    prev = p;
  }
}

void Basis(Vec axis, Vec& u, Vec& v) {
  Vec ref = std::fabs(axis.z) < 0.9f ? Vec{0, 0, 1} : Vec{1, 0, 0};
  u = Norm(Cross(axis, ref));
  v = Cross(axis, u);
}

void Sphere(const Sink& s, const Xf& t, Vec c, float r) {
  Ring(s, t, c, {1, 0, 0}, {0, 1, 0}, r, 16);
  Ring(s, t, c, {1, 0, 0}, {0, 0, 1}, r, 16);
  Ring(s, t, c, {0, 1, 0}, {0, 0, 1}, r, 16);
}

// Capsule around the segment a..b (local space of t).
void Capsule(const Sink& s, const Xf& t, Vec a, Vec b, float r) {
  Vec d = b - a;
  if (Len(d) < 0.01f) return Sphere(s, t, a, r);
  Vec ax = Norm(d), u, v;
  Basis(ax, u, v);
  Ring(s, t, a, u, v, r, 16);
  Ring(s, t, b, u, v, r, 16);
  for (Vec side : {u, v, u * -1.0f, v * -1.0f}) s.L(t.P(a + side * r), t.P(b + side * r));
  // end caps: half circles through the axis
  Ring(s, t, b, u, ax, r, 8, 0, kPi);
  Ring(s, t, b, v, ax, r, 8, 0, kPi);
  Ring(s, t, a, u, ax * -1.0f, r, 8, 0, kPi);
  Ring(s, t, a, v, ax * -1.0f, r, 8, 0, kPi);
}

void Box(const Sink& s, const Xf& t, Vec c, Vec h) {
  Vec p[8];
  for (int i = 0; i < 8; ++i)
    p[i] = t.P(c + Vec{(i & 1) ? h.x : -h.x, (i & 2) ? h.y : -h.y, (i & 4) ? h.z : -h.z});
  static const int e[12][2] = {{0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3}, {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
  for (auto& k : e) s.L(p[k[0]], p[k[1]]);
}

// Upright cylinder (world Z), half height h.
void Cylinder(const Sink& s, Vec c, float r, float h) {
  Xf id;
  Ring(s, id, c + Vec{0, 0, h}, {1, 0, 0}, {0, 1, 0}, r, 20);
  Ring(s, id, c - Vec{0, 0, h}, {1, 0, 0}, {0, 1, 0}, r, 20);
  for (int i = 0; i < 4; ++i) {
    float a = i * kPi * 0.5f;
    Vec o{std::cos(a) * r, std::sin(a) * r, 0};
    s.L(c + o + Vec{0, 0, h}, c + o - Vec{0, 0, h});
  }
}

// Prism over a polygon of the local XY plane, from z0 to z1 (vertical edges only at its corners).
void Prism(const Sink& s, const Xf& t, const std::vector<std::pair<float, float>>& poly, float z0, float z1) {
  size_t n = poly.size();
  if (n < 2) return;
  for (size_t i = 0; i < n; ++i) {
    auto [ax, ay] = poly[i];
    auto [bx, by] = poly[(i + 1) % n];
    s.L(t.P({ax, ay, z0}), t.P({bx, by, z0}));
    s.L(t.P({ax, ay, z1}), t.P({bx, by, z1}));
    auto [px, py] = poly[(i + n - 1) % n];
    float d1x = ax - px, d1y = ay - py, d2x = bx - ax, d2y = by - ay;
    float l = std::sqrt((d1x * d1x + d1y * d1y) * (d2x * d2x + d2y * d2y));
    if (l < 1e-6f || (d1x * d2x + d1y * d2y) / l < 0.94f) s.L(t.P({ax, ay, z0}), t.P({ax, ay, z1}));  // > 20 degrees
  }
}

// Clip a polygon to the half plane a*x + b*y <= c (Sutherland-Hodgman).
std::vector<std::pair<float, float>> ClipPoly(const std::vector<std::pair<float, float>>& in, float a, float b, float c) {
  std::vector<std::pair<float, float>> out;
  for (size_t i = 0; i < in.size(); ++i) {
    auto p = in[i], q = in[(i + 1) % in.size()];
    float dp = a * p.first + b * p.second - c, dq = a * q.first + b * q.second - c;
    if (dp <= 0) out.push_back(p);
    if ((dp < 0) != (dq < 0) && dp != dq) {
      float k = dp / (dp - dq);
      out.push_back({p.first + (q.first - p.first) * k, p.second + (q.second - p.second) * k});
    }
  }
  return out;
}

// NTCombat_StrikeVolume_Arc: the game queries a box (GetPhysXCollisionParameters: centre = Range/2 forward and
// Height/2 up, extent = Range/2, BoxWidth/2, Height/2) and keeps what lies within Range and the Angle. Drawn: the
// pie slice (radius r, +-half around X) cut by that box, from the strike's location up to its height.
void ArcVolume(const Sink& s, const Xf& t, float r, float half, float width, float h) {
  std::vector<std::pair<float, float>> poly;
  int segs = std::max(4, (int)(half * 2 / (kPi / 16)));
  if (half < kPi - 0.01f) poly.push_back({0.0f, 0.0f});
  for (int i = 0; i <= segs; ++i) {
    float a = -half + 2 * half * i / segs;
    poly.push_back({std::cos(a) * r, std::sin(a) * r});
  }
  if (half >= kPi - 0.01f) poly.pop_back();  // full circle: no repeated point
  poly = ClipPoly(poly, -1, 0, 0);  // x >= 0
  if (width > 0) {
    poly = ClipPoly(poly, 0, 1, width * 0.5f);
    poly = ClipPoly(poly, 0, -1, width * 0.5f);
  }
  Prism(s, t, poly, 0, h);
}

// Cone along local X: radius rn at 0, rf at h.
void Cone(const Sink& s, const Xf& t, float h, float rn, float rf) {
  Ring(s, t, {0, 0, 0}, {0, 1, 0}, {0, 0, 1}, std::max(rn, 0.5f), 16);
  Ring(s, t, {h, 0, 0}, {0, 1, 0}, {0, 0, 1}, rf, 16);
  for (int i = 0; i < 4; ++i) {
    float a = i * kPi * 0.5f;
    Vec d{0, std::cos(a), std::sin(a)};
    s.L(t.P(d * rn), t.P(Vec{h, 0, 0} + d * rf));
  }
}

// ------------------------------------------------------------------ settings
std::atomic<bool> g_on[kCats];
std::atomic<bool> g_moveCapsule[2];  // enemies, player
std::atomic<float> g_linger{0.3f};
std::mutex g_optMu;
Options g_opt;

std::mutex g_frameMu;
std::shared_ptr<const Frame> g_frame = std::make_shared<Frame>();
std::mutex g_statMu;
Stats g_stats;
std::atomic<float> g_drawMs{0};

// ------------------------------------------------------------------ game thread state
unsigned g_gen = ~0u;
double g_clock = 0;  // world seconds (stops in pause, follows slow motion)
ULONGLONG g_lastEvent = 0;

// Characters: physics asset bodies, parsed once per asset.
struct Elem {
  int type;  // 0 sphere, 1 box, 2 sphyl
  Xf tm;
  float a, b, c;
};
struct Body {
  ue3::FNameRaw bone;
  std::vector<Elem> elems;
};
std::unordered_map<uintptr_t, std::vector<Body>> g_assets;
std::map<std::tuple<uintptr_t, int, int>, int> g_boneIdx;  // (skeletal mesh, name) -> bone index

// Strikes and projectiles.
struct Ghost {
  uintptr_t key;
  double t;
  uint32_t col;
  std::vector<Line> lines;
  Vec labelAt;
  std::string label;
  float minLife = 0;  // instant events (direct hits) stay at least this long, whatever the slider says
  bool area = false;  // explosions / damage zones (own category and "Keep on screen")
  bool strike = false;  // an explosion that is a boss' blow (Mundus' fists): also part of Attack hitboxes
};
std::deque<Ghost> g_ghosts;
// Explosions and other damage zones (Cat::Area): live sources -> last capture; "active" while they can hurt.
struct AreaSrc {
  double lastCapture = -1;
  bool active = false;
  float hold = 0.1f;  // the last shape stays bright this long without a new capture (damage zones tick slowly)
};
std::unordered_map<uintptr_t, AreaSrc> g_areas;
// Dev / autorun "area_test": an explosion / damage zone of the game spawned next to Dante, its hits on him counted
uintptr_t g_testSrc = 0;
std::string g_testName;
int g_testHits = 0;
float g_testDmg = 0, g_testMin = 1e9f, g_testMax = 0;
std::atomic<float> g_areaLinger{0.5f};
struct Strike {
  uintptr_t owner = 0;
  double lastCapture = -1;
  std::string label;
};
std::unordered_map<uintptr_t, Strike> g_strikes;      // running strike processes
std::unordered_map<uintptr_t, double> g_projectiles;  // projectile -> last capture
struct Marker {
  Vec p;
  double t;
  bool dante;
};
std::deque<Marker> g_markers;
struct VolumeHit {
  double t = -1;
  uintptr_t owner = 0;
} g_lastVolumeHit;  // the last strike volume / projectile that found a victim
int g_probe = 0;  // Dev: log this many strikes / projectiles in detail (their first shape)
std::unordered_set<uintptr_t> g_probed;

// Triggers (Kismet Touch / Used events with an actor in the level as their originator).
enum class TKind { Other, Cutscene, Arena, Loading };
struct Trigger {
  uintptr_t ev = 0, orig = 0;
  TKind kind = TKind::Other;
  std::string label, path;
  std::string loads;  // loading zones: "loads Hall1_Geom; unloads Foyer_Geom" (may be empty)
};
// Loading zones that are not script triggers: the level's LevelStreamingVolumes. The engine keeps their levels
// loaded / visible while the view point is inside one of them.
struct StreamVol {
  uintptr_t vol = 0;
  std::string label;              // "Loading: Hall1_Geom, Hall2_Geom"
  std::vector<uintptr_t> levels;  // LevelStreaming objects
};
std::vector<StreamVol> g_streamVols;
std::unordered_map<uintptr_t, uint8_t> g_inVol;       // volume -> 1 when Dante was inside (log)
std::unordered_map<uintptr_t, uint8_t> g_levelState;  // LevelStreaming -> bit 0 loaded, bit 1 visible (log)
std::vector<Trigger> g_triggers;
// Check of the classification in the log: a trigger fired -> what the game did in the next seconds.
std::unordered_map<uintptr_t, int> g_trigCount;
struct Fired {
  std::string what;
  ULONGLONG at;
  int enemies;
  bool cinematic;
};
std::vector<Fired> g_fired;
struct Scan {
  bool running = false;
  int next = 0;
  std::vector<uintptr_t> events;
  std::unordered_multimap<int, uintptr_t> remote;  // SeqEvent_RemoteEvent by EventName index
  std::vector<uintptr_t> walls, pains, streamVols;
} g_scan;
std::vector<uintptr_t> g_walls;  // blocking volumes of the loaded levels (last finished scan)
std::vector<uintptr_t> g_pains;  // pain volumes of the loaded levels (Level hazards)
ULONGLONG g_nextScan = 0;
// BrushComponent -> its convex elements in local space: outline edges + a grid on the faces (invisible walls)
struct ConvexShape {
  std::vector<std::pair<Vec, Vec>> edges, grid;
  std::vector<bool> round;  // per edge: between two faces of a rounded side
  std::vector<std::pair<int, int>> gridFaces;  // grid lines of each face: [first, last)
  struct Plane {
    Vec p, n;  // local
  };
  std::vector<std::vector<Plane>> hulls;
};
std::unordered_map<uintptr_t, ConvexShape> g_convex;
// Trigger grids in world space (loading zones are whole rooms: thousands of grid lines). Rebuilt when the
// component moves; a face whose box is farther than 25 m from the camera is skipped as a whole.
struct WorldGrid {
  float m[16] = {};
  std::vector<std::pair<Vec, Vec>> lines;
  struct FaceBox {
    Vec lo, hi;
    int first, last;
  };
  std::vector<FaceBox> faces;
};
std::unordered_map<uintptr_t, WorldGrid> g_worldGrid;
std::atomic<bool> g_wallGrid{true};
// hidden behind walls (render thread): lines for the D3D9 hook's layer, groups seen by its occlusion queries
std::atomic<bool> g_occLive{false};
Occluded g_occ;
std::unordered_map<uint32_t, bool> g_groupVisible;
std::atomic<bool> g_occludeAll{false};  // Dev: every category hidden behind walls (to check the depth test)
game::Pov g_lastCam;       // render thread
bool g_lastCamOk = false;
std::atomic<float> g_testPlane{0};  // Dev

// Class caches.
enum ClassFlag : uint32_t {
  kStrikeProc = 1, kProjectile = 2, kTouchEvent = 4, kRemoteEvent = 8, kArena = 16, kCutscene = 32,
  kInterp = 64, kSequence = 128, kActivateRemote = 256, kFinishSequence = 512, kSeqActivated = 1024,
  kVolArc = 2048, kVolCapsule = 4096, kVolCone = 8192, kVolTwoArcs = 16384, kCylinderComp = 32768,
  kBrushComp = 65536, kDirector = 131072, kSequenceEvent = 262144, kWall = 524288,
  kExplosion = 1u << 20, kRadialDamager = 1u << 21, kBallistic = 1u << 22, kShockwave = 1u << 23, kPainVolume = 1u << 24,
  kAttackActor = 1u << 25, kChargeAction = 1u << 26, kEnvAttacker = 1u << 27, kStreamAct = 1u << 28,
  kStreamVol = 1u << 29,
};
std::unordered_map<uintptr_t, uint32_t> g_classFlags;
uint32_t Flags(uintptr_t obj) {
  uintptr_t cls = ue3::ObjClass(obj);
  if (!cls) return 0;
  auto it = g_classFlags.find(cls);
  if (it != g_classFlags.end()) return it->second;
  uint32_t f = 0;
  auto is = [&](const char* n) { return ue3::IsChildOf(cls, n); };
  if (is("NTCombat_ProcessStrike")) f |= kStrikeProc;
  if (is("NTCombat_Projectile")) f |= kProjectile;
  if (is("SequenceEvent")) f |= kSequenceEvent;
  if (is("SeqEvent_Touch") || is("SeqEvent_Used")) f |= kTouchEvent;
  if (is("SeqEvent_RemoteEvent")) f |= kRemoteEvent;
  if (is("SeqEvent_SequenceActivated")) f |= kSeqActivated;
  // the level script starting a fight: an encounter (arena lock + waves) or a wave spawn
  if (is("DVSeqAct_BeginEncounter") || is("DVSeqAct_Encounter") || is("DVSeqAct_EncounterWave") ||
      is("DVSeqAct_EnemyWaveManager") || is("DVSeqAct_EncounterUnmanaged") || is("NTSeqAct_SpawnWave"))
    f |= kArena;
  // ... or a cutscene: the game's cinematic actions; a matinee counts only with a director (camera cuts)
  if (is("NTSeqAct_PlayCinematic") || is("DVSeqAct_PlayCinematicAndMatinee") || is("NTSeqAct_CinematicNode") ||
      is("SeqAct_ToggleCinematicMode") || is("NTSeqAct_ShowCutsceneTextScreen"))
    f |= kCutscene;
  if (is("SeqAct_Interp")) f |= kInterp;
  // ... or loads / unloads parts of the level (a loading zone)
  if (is("SeqAct_LevelStreamingBase") || is("SeqAct_LevelVisibility") || is("SeqAct_PrepareMapChange") ||
      is("SeqAct_CommitMapChange") || is("SeqAct_NT_StreamLevelsBehindBink") || is("DVSeqAct_LoadingScreen"))
    f |= kStreamAct;
  if (is("LevelStreamingVolume")) f |= kStreamVol;
  if (is("Sequence")) f |= kSequence;
  if (is("SeqAct_ActivateRemoteEvent")) f |= kActivateRemote;
  if (is("SeqAct_FinishSequence")) f |= kFinishSequence;
  if (is("NTCombat_StrikeVolume_TwoArcs")) f |= kVolTwoArcs;
  else if (is("NTCombat_StrikeVolume_Arc")) f |= kVolArc;
  else if (is("NTCombat_StrikeVolume_Capsule")) f |= kVolCapsule;
  else if (is("NTCombat_StrikeVolume_Cone")) f |= kVolCone;
  if (is("CylinderComponent")) f |= kCylinderComp;
  if (is("BrushComponent")) f |= kBrushComp;
  if (is("InterpGroupDirector")) f |= kDirector;
  // invisible walls: what pawns collide with (camera blocking volumes are a separate tree and stay out)
  if (is("BlockingVolume") || is("DynamicBlockingVolume") || is("NTCollisionVolume")) f |= kWall;
  // damage zones (Explosions & area damage)
  if (is("NTExplosion")) f |= kExplosion;
  if (is("DVRadialDamager")) f |= kRadialDamager;
  if (is("NTCombat_Ballistic")) f |= kBallistic;
  if (is("DVCombat_Shockwave")) f |= kShockwave;
  if (is("NTPainVolume")) f |= kPainVolume;
  // attacks that are actors hitting by their own shape: homing / targeted projectiles (Witch swords...), touch
  // actors (Witch gun shards, Rage spikes), ricochet shots
  if (is("NTCombat_ProjectileTargeted") || is("DVGunShardsActor") || is("DVCombat_RageSpikeCluster") ||
      is("DVCombat_RicoShotProjectile") || is("DVHomingMissile") || is("DVCombat_MundusAttackObject_Single"))
    f |= kAttackActor;  // the last one: debris Mundus throws (#36), its volume is in its definition
  // Tyrant / Butcher charge: the body itself hits (Touch / CollisionNotify of the moving pawn)
  if (is("DVAction_ChargeableEnemy_Attack")) f |= kChargeAction;
  // boss attacks out of the level (Hunter's blades, Mundus' Spawn snakes...): a damage cylinder while striking
  if (is("DVEnvironmentAttackerBase")) f |= kEnvAttacker;
  g_classFlags[cls] = f;
  return f;
}

// Function names the observer reacts to (name index, resolved once).
struct Names {
  int started = -1, stopped = -1, tick = -1, processTick = -1, contacted = -1, strikeCb = -1, contact = -1;
  int destroyed = -1, damageTick = -1, preBegin = -1, postBegin = -1, touch = -1, afterDelay = -1;
  int onStart = -1, onTick = -1, cleanup = -1;
  bool ok = false;
  void Resolve() {
    onStart = ue3::FindNameIndex("OnStart");
    onTick = ue3::FindNameIndex("OnTick");
    cleanup = ue3::FindNameIndex("CommonCleanup");
    postBegin = ue3::FindNameIndex("PostBeginPlay");
    touch = ue3::FindNameIndex("Touch");
    afterDelay = ue3::FindNameIndex("AfterInitialDelay");
    preBegin = ue3::FindNameIndex("PreBeginPlay");
    destroyed = ue3::FindNameIndex("Destroyed");
    damageTick = ue3::FindNameIndex("DamageTick");
    started = ue3::FindNameIndex("ProcessStarted");
    stopped = ue3::FindNameIndex("ProcessStopped");
    processTick = ue3::FindNameIndex("ProcessTick");
    tick = ue3::FindNameIndex("Tick");
    contacted = ue3::FindNameIndex("Callback_Contacted");
    strikeCb = ue3::FindNameIndex("StrikeCallback");
    contact = ue3::FindNameIndex("ContactInternal");
    ok = started >= 0 && stopped >= 0 && processTick >= 0;
  }
} g_names;

template <class T>
bool ReadAt(uintptr_t obj, const char* field, T& out) {
  game::Field f = game::FieldOf(obj, field);
  return f.ok() && util::Read(obj + f.off, out);
}
bool ReadArr(uintptr_t obj, const char* field, ue3::TArrayRaw& a) {
  return ReadAt(obj, field, a) && a.num >= 0 && a.num < 100000 && (a.num == 0 || a.data);
}
bool ActorLoc(uintptr_t a, Vec& v) { return ReadAt(a, "Location", v); }

Options Opt() {
  std::lock_guard<std::mutex> lk(g_optMu);
  return g_opt;
}

bool InRange(const game::Pov& cam, Vec p, float maxDist, float radius = 0) {
  return Len(p - cam.loc) - radius <= maxDist;
}

std::string Shorten(std::string s, size_t n = 40) { return s.size() > n ? s.substr(0, n - 1) + "~" : s; }

// ------------------------------------------------------------------ characters
const std::vector<Body>& BodiesOf(uintptr_t asset) {
  auto it = g_assets.find(asset);
  if (it != g_assets.end()) return it->second;
  std::vector<Body> out;
  ue3::TArrayRaw setups{};
  if (ReadArr(asset, "BodySetup", setups))
    for (int i = 0; i < setups.num && i < 256; ++i) {
      uintptr_t bs = util::ReadOr<uintptr_t>(setups.data + i * 4);
      if (!ue3::IsObject(bs) || GetBool(bs, "bNoCollision")) continue;
      Body b;
      if (!ReadAt(bs, "BoneName", b.bone)) continue;
      game::Field g = game::FieldOf(bs, "AggGeom");
      if (!g.ok()) continue;
      // KAggregateGeom: SphereElems +0 (0x48 each), BoxElems +0xC (0x50), SphylElems +0x18 (0x4C); TM first
      struct Kind {
        int off, size, type;
      };
      for (Kind k : {Kind{0x0, 0x48, 0}, Kind{0xC, 0x50, 1}, Kind{0x18, 0x4C, 2}}) {
        ue3::TArrayRaw a{};
        if (!util::Read(bs + g.off + k.off, a) || a.num <= 0 || a.num > 32 || !a.data) continue;
        for (int e = 0; e < a.num; ++e) {
          uintptr_t p = a.data + e * k.size;
          float m[16], v[3] = {0, 0, 0};
          if (!util::SafeRead(p, m, sizeof m) || !util::SafeRead(p + 0x40, v, k.type == 1 ? 12 : k.type == 2 ? 8 : 4))
            continue;
          b.elems.push_back({k.type, FromMatrix(m), v[0], v[1], v[2]});
        }
      }
      if (!b.elems.empty()) out.push_back(std::move(b));
    }
  return g_assets[asset] = std::move(out);
}

int BoneIndex(uintptr_t mesh, uintptr_t skel, const ue3::FNameRaw& bone) {
  auto key = std::make_tuple(skel, bone.index, bone.number);
  auto it = g_boneIdx.find(key);
  if (it != g_boneIdx.end()) return it->second;
  int idx = -1;
  engine::Call c(mesh, "MatchRefBone");
  if (c.Valid()) {
    c.Raw(c.ParamName(0).c_str(), &bone, sizeof bone);
    if (c.Invoke()) idx = c.RetInt();
  }
  return g_boneIdx[key] = idx;
}

int DrawCharacter(const Sink& s, uintptr_t pawn, bool moveCapsule) {
  int n = 0;
  uintptr_t mesh = GetObj(pawn, "Mesh");
  uintptr_t asset = mesh ? GetObj(mesh, "PhysicsAsset") : 0;
  uintptr_t skel = mesh ? GetObj(mesh, "SkeletalMesh") : 0;
  ue3::TArrayRaw bases{};
  float l2w[16];
  game::Field lf = mesh ? game::FieldOf(mesh, "LocalToWorld") : game::Field{};
  if (asset && skel && lf.ok() && util::SafeRead(mesh + lf.off, l2w, sizeof l2w) && ReadArr(mesh, "SpaceBases", bases)) {
    Xf comp = FromMatrix(l2w);
    for (const Body& b : BodiesOf(asset)) {
      int bi = BoneIndex(mesh, skel, b.bone);
      if (bi < 0 || bi >= bases.num) continue;
      struct {
        float q[4];
        Vec t;
        float s;
      } atom;
      if (!util::Read(bases.data + bi * 0x20, atom)) continue;
      Xf bone = Then(FromQuat(atom.q, atom.t, atom.s != 0 ? atom.s : 1.0f), comp);
      for (const Elem& e : b.elems) {
        Xf t = Then(e.tm, bone);
        if (e.type == 0) Sphere(s, t, {}, e.a);
        else if (e.type == 1) Box(s, t, {}, Vec{e.a, e.b, e.c} * 0.5f);
        else Capsule(s, t, {0, 0, -e.b * 0.5f}, {0, 0, e.b * 0.5f}, e.a);
        ++n;
      }
    }
  }
  if (moveCapsule) {
    // NTPawn.worldCollision { bool UprightCapsule; Vector LocationOffset; float CollisionHeight, CollisionRadius }
    game::Field wc = game::FieldOf(pawn, "worldCollision");
    Vec loc{}, off{};
    float hr[2];
    if (wc.ok() && ActorLoc(pawn, loc) && util::Read(pawn + wc.off + 4, off) && util::SafeRead(pawn + wc.off + 0x10, hr, 8) &&
        hr[1] > 1 && hr[0] > 1 && hr[0] < 5000) {
      Sink dim{s.out, WithAlpha(s.col, 0.45f)};
      // the character's location is at its feet (DmC pawns): the capsule stands on it
      Cylinder(dim, loc + off + Vec{0, 0, hr[0]}, hr[1], hr[0]);
      ++n;
    }
  }
  return n;
}

// ------------------------------------------------------------------ strike volumes
// One strike volume at a location/rotation (the strike process's m_Location / m_Rotation; projectiles: the same
// values their Tick passes to IntersectCheck).
bool VolumeLines(const Sink& s, uintptr_t vol, Vec loc, const int rot[3], std::string* info = nullptr) {
  if (!ue3::IsObject(vol)) return false;
  uint32_t f = Flags(vol);
  Xf base = FromRot(rot, loc);
  char b[256];
  if (f & kVolCapsule) {
    // the capsule starts at the (offset) location and reaches Length forward (GetThreatCylinder: range =
    // Length + the attacker's radius); projectiles centre it themselves (GetStrikeVolumeLocation)
    float r = GetFloat(vol, "Radius"), len = GetFloat(vol, "Length");
    Vec offLoc{};
    int offRot[3] = {0, 0, 0};
    ReadAt(vol, "m_LocationOffset", offLoc);
    game::Field fr = game::FieldOf(vol, "m_RotationOffset");
    if (fr.ok()) util::SafeRead(vol + fr.off, offRot, 12);
    Xf t = Then(FromRot(offRot, offLoc), base);
    Capsule(s, t, {0, 0, 0}, {len, 0, 0}, r);
    if (info) snprintf(b, sizeof b, "capsule r %.0f len %.0f off (%.0f %.0f %.0f) rot (%d %d %d)", r, len, offLoc.x, offLoc.y, offLoc.z, offRot[0], offRot[1], offRot[2]);
  } else if (f & kVolArc) {
    float r = GetFloat(vol, "Range"), ang = GetFloat(vol, "Angle"), h = GetFloat(vol, "Height"), w = GetFloat(vol, "BoxWidth");
    ArcVolume(s, base, r, std::clamp(ang, 0.5f, 360.0f) * 0.5f * kPi / 180.0f, w, h);
    if (info) snprintf(b, sizeof b, "arc range %.0f angle %.0f height %.0f boxwidth %.0f", r, ang, h, w);
  } else if (f & kVolCone) {
    float h = GetFloat(vol, "m_Height"), rf = GetFloat(vol, "m_FarRadius"), rn = GetFloat(vol, "m_NearRadius");
    Cone(s, base, h, rn, rf);
    if (info) snprintf(b, sizeof b, "cone h %.0f near %.0f far %.0f", h, rn, rf);
  } else if (f & kVolTwoArcs) {
    bool any = false;
    std::string sub;
    for (const char* which : {"One", "Two"}) {
      char fa[48], fo[48];
      snprintf(fa, sizeof fa, "m_Arc%s", which);
      snprintf(fo, sizeof fo, "m_Arc%sRotationOffset", which);
      int off[3] = {0, 0, 0};
      game::Field fr = game::FieldOf(vol, fo);
      if (fr.ok()) util::SafeRead(vol + fr.off, off, 12);
      int r2[3] = {rot[0] + off[0], rot[1] + off[1], rot[2] + off[2]};  // Add_RotatorRotator, as its DrawDebug
      std::string si;
      any |= VolumeLines(s, GetObj(vol, fa), loc, r2, info ? &si : nullptr);
      sub += " [" + si + "]";
    }
    if (info) snprintf(b, sizeof b, "two arcs%s", sub.c_str());
    if (!any) return false;
  } else {
    if (info) *info = "unknown volume " + ue3::ClassNameOf(vol);
    return false;
  }
  if (info) *info = b;
  return true;
}

// Dev probe: what the game's own natives say about a volume at this location (arc: the PhysX box it queries;
// capsule: the location/rotation after its offsets).
void Probe(uintptr_t vol, Vec loc, const int rot[3], const std::string& mine) {
  uint32_t f = Flags(vol);
  std::string extra;
  char b[256];
  if (f & kVolArc) {
    engine::Call c(vol, "GetPhysXCollisionParameters");
    if (c.Valid()) {
      c.Raw(c.ParamName(2).c_str(), &loc, 12).Raw(c.ParamName(3).c_str(), rot, 12);
      if (c.Invoke()) {
        const float* ce = (const float*)c.ParamData(0);
        const float* ex = (const float*)c.ParamData(1);
        const float* al = (const float*)c.ParamData(2);
        const int* ar = (const int*)c.ParamData(3);
        snprintf(b, sizeof b, " | physx centre (%.0f %.0f %.0f) extent (%.0f %.0f %.0f) arcloc (%.0f %.0f %.0f) arcrot (%d %d %d)",
                 ce[0] - loc.x, ce[1] - loc.y, ce[2] - loc.z, ex[0], ex[1], ex[2], al[0] - loc.x, al[1] - loc.y, al[2] - loc.z, ar[0], ar[1], ar[2]);
        extra = b;
      } else {
        extra = " | physx call failed: " + c.Error();
      }
    }
  } else if (f & kVolCapsule) {
    engine::Call c(vol, "TransformWithOffsets");
    if (c.Valid()) {
      c.Raw(c.ParamName(0).c_str(), &loc, 12).Raw(c.ParamName(1).c_str(), rot, 12);
      if (c.Invoke()) {
        const float* l = (const float*)c.ParamData(0);
        const int* r = (const int*)c.ParamData(1);
        snprintf(b, sizeof b, " | game offsets -> loc (%.1f %.1f %.1f) rot (%d %d %d)", l[0] - loc.x, l[1] - loc.y, l[2] - loc.z, r[0], r[1], r[2]);
        extra = b;
      }
    }
  }
  LOG("visuals: probe %s at (%.0f %.0f %.0f) rot (%d %d %d): %s%s", ue3::PathName(vol).c_str(), loc.x, loc.y, loc.z, rot[0], rot[1], rot[2],
      mine.c_str(), extra.c_str());
}

std::string StrikeLabel(uintptr_t proc) {
  // DVCombat_StrikeDef lives inside its action: Dante_Melee.Actions.Action_Dante_Rebellion_Combo1.DVCombat_StrikeDef_0
  uintptr_t def = GetObj(proc, "m_Def");
  std::string a = def ? ue3::ObjName(ue3::ObjOuter(def)) : "";
  for (const char* pre : {"Action_Dante_", "Action_", "R_Attack_", "Attack_"})
    if (a.rfind(pre, 0) == 0) {
      a = a.substr(strlen(pre));
      break;
    }
  return Shorten(a, 32);
}

bool IsDante(uintptr_t owner) { return owner && owner == game::W().pawn; }

void AddGhost(uintptr_t key, uintptr_t owner, uintptr_t vol, Vec loc, const int rot[3], const std::string& label) {
  Ghost g;
  g.key = key;
  g.t = g_clock;
  g.col = IsDante(owner) ? Color(Cat::Hitbox) : EnemyHitboxColor();
  g.label = label;
  g.labelAt = loc;
  Sink s{&g.lines, g.col};
  std::string info;
  bool probe = g_probe > 0 && g_probed.insert(key).second;
  if (!VolumeLines(s, vol, loc, rot, probe ? &info : nullptr)) {
    if (probe) LOG("visuals: probe %s: no shape (%s)", ue3::ObjName(key).c_str(), info.c_str());
    return;
  }
  if (probe) {
    --g_probe;
    LOG("visuals: strike %s owner %s label '%s'", ue3::ObjName(key).c_str(), ue3::ObjName(owner).c_str(), label.c_str());
    Probe(vol, loc, rot, info);
  }
  g_ghosts.push_back(std::move(g));
  if (g_ghosts.size() > 600) g_ghosts.pop_front();
}

void CaptureStrike(uintptr_t proc, bool force) {
  auto it = g_strikes.find(proc);
  if (it == g_strikes.end()) return;
  // one shape per 1/60 s of game time is enough for the trail (high frame rates would pile up copies)
  if (!force && it->second.lastCapture >= 0 && g_clock - it->second.lastCapture < 1.0 / 60.0) return;
  uintptr_t vol = GetObj(proc, "m_StrikeVolume");
  Vec loc{};
  int rot[3];
  game::Field fr = game::FieldOf(proc, "m_Rotation");
  if (!vol || !ReadAt(proc, "m_Location", loc) || !fr.ok() || !util::SafeRead(proc + fr.off, rot, 12)) return;
  if (loc.x == 0 && loc.y == 0 && loc.z == 0) return;  // not placed yet
  it->second.lastCapture = g_clock;
  AddGhost(proc, it->second.owner, vol, loc, rot, it->second.label);
}

void CaptureProjectile(uintptr_t proj) {
  double& last = g_projectiles[proj];
  if (last > 0 && g_clock - last < 1.0 / 60.0) return;
  last = g_clock;
  uintptr_t vol = GetObj(proj, "m_StrikeVolume");
  if (!vol) vol = GetObj(proj, "m_StrikeVolume_Auto");
  Vec loc{};
  int rot[3];
  game::Field fr = game::FieldOf(proj, "Rotation");
  if (!vol || !ActorLoc(proj, loc) || !fr.ok() || !util::SafeRead(proj + fr.off, rot, 12)) {
    if (g_probe > 0 && g_probed.insert(proj).second)
      LOG("visuals: probe projectile %s: no strike volume (m_StrikeVolume %s, auto %s)", ue3::ObjName(proj).c_str(),
          ue3::ObjName(GetObj(proj, "m_StrikeVolume")).c_str(), ue3::ObjName(GetObj(proj, "m_StrikeVolume_Auto")).c_str());
    return;
  }
  // NTCombat_Projectile.GetStrikeVolumeRotation / GetStrikeVolumeLocation: the automatic capsule stands up
  // (pitch +90) and is centred on the projectile
  uintptr_t params = GetObj(proj, "m_Parameters");
  if (!(params && GetBool(params, "m_UseCustomStrikeVolume"))) {
    rot[0] += 16384;
    loc = loc - FromRot(rot).x * (GetFloat(vol, "Length") * 0.5f);
  }
  AddGhost(proj, GetObj(proj, "m_OwningPawn"), vol, loc, rot, "");
}

// Attacks that are actors (homing swords, touch shards, spikes): their strike volume along the way they move, or
// their collision component; every frame while alive.
std::unordered_set<uintptr_t> g_attackActors;
std::unordered_map<uintptr_t, double> g_charges;  // charge actions -> last OnTick
bool DrawVolume(const Sink& sink, uintptr_t actor, const game::Pov& cam, float maxDist, Vec& top, bool fade = false,
                bool grid = false, bool gridNear = false, bool outline = false);
void CaptureAttackActor(uintptr_t a, const game::Pov& cam) {
  double& last = g_projectiles[a];
  if (last > 0 && g_clock - last < 1.0 / 60.0) return;
  last = g_clock;
  uintptr_t owner = 0;
  for (const char* fo : {"m_NTPawnOwner", "m_PawnOwner", "m_OwnerPawn", "m_OwningPawn", "Instigator", "Owner"})
    if (!owner && game::FieldOf(a, fo).ok()) owner = GetObj(a, fo);
  Ghost g;
  g.key = a;
  g.t = g_clock;
  g.col = IsDante(owner) ? Color(Cat::Hitbox) : EnemyHitboxColor();
  Sink s{&g.lines, g.col};
  Vec loc{};
  if (!ActorLoc(a, loc)) return;
  uintptr_t vol = game::FieldOf(a, "m_StrikeVolume").ok() ? GetObj(a, "m_StrikeVolume") : 0;
  uintptr_t def = !vol && game::FieldOf(a, "m_AttackObjectDef").ok() ? GetObj(a, "m_AttackObjectDef") : 0;
  if (def) {  // Mundus' debris: faint while it circles around him, bright once it flies at its target
    vol = GetObj(def, "m_AttackVolume");
    if (!GetObj(a, "m_AttackTarget") || GetFloat(a, "m_AttackTime") <= 0) s.col = g.col = WithAlpha(g.col, 0.35f);
  }
  bool ok = false;
  if (vol && (Flags(vol) & (kVolCapsule | kVolArc | kVolCone | kVolTwoArcs))) {
    Vec dir{};
    ReadAt(a, "m_MovementDirection", dir);
    int rot[3] = {0, 0, 0};
    if (Len(dir) < 0.1f) {
      game::Field fr = game::FieldOf(a, "Rotation");
      if (fr.ok()) util::SafeRead(a + fr.off, rot, 12);
      dir = FromRot(rot).x;
    } else {
      dir = Norm(dir);
      rot[0] = (int)(std::atan2(dir.z, std::sqrt(dir.x * dir.x + dir.y * dir.y)) * 32768.0f / kPi);
      rot[1] = (int)(std::atan2(dir.y, dir.x) * 32768.0f / kPi);
    }
    // a capsule centred on the projectile along its way (as NTCombat_Projectile's automatic one)
    if (Flags(vol) & kVolCapsule) loc = loc - dir * (GetFloat(vol, "Length") * 0.5f);
    ok = VolumeLines(s, vol, loc, rot);
    g.labelAt = loc;
  }
  if (!ok) {
    Vec top{};
    ok = DrawVolume(s, a, cam, FLT_MAX, top);
    g.labelAt = top;
  }
  if (!ok) return;
  std::string cn = ue3::ClassNameOf(a);
  for (const char* pre : {"DVCombat_", "NTCombat_", "DV", "NT"})
    if (cn.rfind(pre, 0) == 0) {
      cn = cn.substr(strlen(pre));
      break;
    }
  g.label = cn;
  g_ghosts.push_back(std::move(g));
  if (g_ghosts.size() > 800) g_ghosts.pop_front();
}

// ------------------------------------------------------------------ explosions & area damage
// Sphere of radius r around the origin of t, cut to |local z| <= h (h >= r: the whole sphere): an equator, rings
// where the cut meets the sphere and 8 arcs between them.
void SphereSlab(const Sink& s, const Xf& t, float r, float h) {
  float a = h >= r ? kPi * 0.5f : std::asin(std::clamp(h / r, 0.0f, 1.0f));
  Ring(s, t, {}, {1, 0, 0}, {0, 1, 0}, r, 32);
  if (h < r) {
    float rr = std::sqrt(std::max(0.0f, r * r - h * h));
    Ring(s, t, {0, 0, h}, {1, 0, 0}, {0, 1, 0}, rr, 24);
    Ring(s, t, {0, 0, -h}, {1, 0, 0}, {0, 1, 0}, rr, 24);
  }
  for (int k = 0; k < 8; ++k) {
    float d = k * kPi / 4;
    Ring(s, t, {}, {std::cos(d), std::sin(d), 0}, {0, 0, 1}, r, 8, -a, a);
  }
}

// Readable name of a parameters object: its own name (TankDrone_Combat.Misc.Explosion_SlamAttack -> SlamAttack), or
// the name of the attack it sits in when it is an unnamed sub-object (..._Explosion_0).
std::string ParamsName(uintptr_t par) {
  if (!par) return "";
  std::string a = ue3::ObjName(par);
  if (a.find("Parameters_") != std::string::npos || a.find("Featurelet") != std::string::npos)
    a = ue3::ObjName(ue3::ObjOuter(par));
  for (const char* pre : {"Default__", "Action_Dante_", "Dante_Ranged_", "Dante_", "Explosion_", "Action_"})
    if (a.rfind(pre, 0) == 0) a = a.substr(strlen(pre));
  return Shorten(a, 32);
}

// NTExplosion (NTExplosion.ExplosionTick / ProcessActorHit): an actor is a candidate when its Location (the feet of a
// DmC pawn) is within the current radius of the explosion's Location; its distance (closest point of its collision)
// then picks the first damage band (CombatDamageData: fRadius, optional MaxHeight along the explosion's up axis)
// that covers it. Drawn: the sphere of min(current radius, largest band), cut by that band's height limit; smaller
// bands as fainter rings. Growing explosions are captured every tick. hurting: running and past its build-up.
bool ExplosionLines(const Sink& s, uintptr_t ex, bool& hurting, Vec& top, std::string& label) {
  uintptr_t par = GetObj(ex, "m_Parameters");
  Vec loc{};
  int rot[3] = {0, 0, 0};
  game::Field fr = game::FieldOf(ex, "Rotation");
  if (!par || !ActorLoc(ex, loc) || !fr.ok() || !util::SafeRead(ex + fr.off, rot, 12)) return false;
  struct Band {
    float r;
    bool useH;
    float h;
  };
  std::vector<Band> bands;
  ue3::TArrayRaw a{};
  if (ReadArr(par, "CombatDamageData", a))
    for (int i = 0; i < a.num && i < 16; ++i) {
      uintptr_t p = a.data + i * 0x28;  // NTExplosionCombatDamageData: fRadius +0, UseMaxHeight +4 (bit 0), MaxHeight +8
      Band b{util::ReadOr<float>(p), (util::ReadOr<uint32_t>(p + 4) & 1) != 0, util::ReadOr<float>(p + 8)};
      if (b.r > 0 && b.r < 100000) bands.push_back(b);
    }
  if (bands.empty()) return false;  // pushes things / breaks objects, hurts nobody
  std::sort(bands.begin(), bands.end(), [](const Band& x, const Band& y) { return x.r < y.r; });
  float cur = GetFloat(ex, "m_CurrentRadius");
  bool running = GetBool(ex, "m_Running"), buildup = GetFloat(ex, "m_BuildUpTimeLeft") > 0;
  float R = std::min(cur, bands.back().r);
  if (buildup || cur <= 0) R = bands.back().r;  // not exploded yet: where it will hurt (drawn faint)
  if (R < 1) return false;
  hurting = running && !buildup && cur > 0;
  Xf t = FromRot(rot, loc);
  Sink o = s;
  if (buildup || cur <= 0) o.col = WithAlpha(s.col, 0.35f);
  const Band& outer = bands.back();
  SphereSlab(o, t, R, outer.useH ? std::min(outer.h, R) : R);
  Sink in = o;
  in.col = WithAlpha(o.col, 0.55f);
  for (size_t i = 0; i + 1 < bands.size(); ++i)
    if (bands[i].r < R - 1) Ring(in, t, {}, {1, 0, 0}, {0, 1, 0}, bands[i].r, 24);
  float donut = GetFloat(par, "m_DonutWidth");
  if (GetBool(par, "m_UseDonutWidth") && cur > donut && donut > 0)  // standing inside the ring is safe
    Ring(in, t, {}, {1, 0, 0}, {0, 1, 0}, cur - donut, 24);
  top = t.P({0, 0, outer.useH ? std::min(outer.h, R) : R});
  label = ParamsName(par);
  if (label.empty()) label = "Explosion";
  if (buildup) label += " (about to go off)";
  return true;
}

// Largest damage band of explosion parameters (0 = hurts nobody).
float ExplosionReach(uintptr_t par) {
  float r = 0;
  ue3::TArrayRaw a{};
  if (par && ReadArr(par, "CombatDamageData", a))
    for (int i = 0; i < a.num && i < 16; ++i) {
      float v = util::ReadOr<float>(a.data + i * 0x28);
      if (v > r && v < 100000) r = v;
    }
  return r;
}

// Grenades / bombs in flight (NTCombat_Ballistic): their collision cylinder and a faint ring where their
// explosion will reach (the explosion itself is an NTExplosion, drawn when it goes off).
std::unordered_set<uintptr_t> g_ballistics;
std::unordered_set<uintptr_t> g_envAttackers;
void BallisticLines(const Sink& s, uintptr_t b, Vec& top) {
  Vec loc{};
  if (!ActorLoc(b, loc)) return;
  uintptr_t par = GetObj(b, "m_Parameters");
  float r = 0, h = 0;
  if (uintptr_t cyl = GetObj(b, "m_CylinderComp")) r = GetFloat(cyl, "CollisionRadius"), h = GetFloat(cyl, "CollisionHeight");
  if ((r <= 0 || h <= 0) && par) r = GetFloat(par, "m_fCollisionRadius"), h = GetFloat(par, "m_fCollisionHeight");
  if (r > 0 && r < 2000 && h > 0 && h < 2000) Cylinder(s, loc, r, h);
  else {
    Xf id;
    Sphere(s, id, loc, 15);
  }
  float reach = 0;
  if (par)
    for (const char* f : {"ExplosionParameters", "m_ExplosionParameters"})
      if (game::FieldOf(par, f).ok()) reach = std::max(reach, ExplosionReach(GetObj(par, f)));
  if (reach > 0) {
    Sink faint = s;
    faint.col = WithAlpha(s.col, 0.4f);
    Xf id;
    Ring(faint, id, loc, {1, 0, 0}, {0, 1, 0}, reach, 32);
  }
  top = loc + Vec{0, 0, std::max(h, 15.0f)};
}

// Devil Trigger start (DVTriggerComponent.ShockwaveTick / IsInShockwave): a circle around the pawn growing at
// ShockwaveSpeed to ShockwaveMaxRadius; enemies whose location is inside it horizontally (any height) are
// launched. Drawn as a cylinder 1 m below to 3 m above the pawn's feet.
void CaptureDtWave(uintptr_t pawn) {
  uintptr_t comp = pawn ? GetObj(pawn, "m_TriggerComponent") : 0;
  if (!comp || !ue3::IsObject(comp) || !GetBool(comp, "m_bShockwaveRunning")) return;
  float r = GetFloat(comp, "m_CurrentShockwaveRadius");
  Vec loc{};
  if (r <= 1 || r > 20000 || !ActorLoc(pawn, loc)) return;
  AreaSrc& as = g_areas[comp];
  if (as.lastCapture == g_clock) return;
  Ghost g;
  g.key = comp;
  g.t = g_clock;
  g.area = true;
  g.col = Color(Cat::Area);
  Sink s{&g.lines, g.col};
  Xf id;
  Ring(s, id, loc + Vec{0, 0, -100}, {1, 0, 0}, {0, 1, 0}, r, 40);
  Ring(s, id, loc, {1, 0, 0}, {0, 1, 0}, r, 40);
  Ring(s, id, loc + Vec{0, 0, 300}, {1, 0, 0}, {0, 1, 0}, r, 40);
  for (int i = 0; i < 8; ++i) {
    float a = i * kPi / 4;
    Vec o{std::cos(a) * r, std::sin(a) * r, 0};
    s.L(loc + o + Vec{0, 0, -100}, loc + o + Vec{0, 0, 300});
  }
  g.label = "Devil Trigger wave";
  g.labelAt = loc + Vec{r, 0, 300};
  as.lastCapture = g_clock;
  as.active = true;
  as.hold = 0.1f;
  g_ghosts.push_back(std::move(g));
}

// Mundus' fists and spit are explosions in the game, to the player they are his attacks: Attack hitboxes shows them too.
bool IsMundusBlow(uintptr_t src) {
  if (!(Flags(src) & kExplosion)) return false;
  uintptr_t who = GetObj(src, "m_Originator");
  return who && ue3::IsObject(who) && ue3::ClassNameOf(who).find("Mundus") != std::string::npos;
}

void CaptureArea(uintptr_t src, bool force = false) {
  if (!ue3::IsObject(src)) return;
  bool strike = g_on[(int)Cat::Hitbox] && IsMundusBlow(src);
  if (!g_on[(int)Cat::Area] && !strike) return;
  AreaSrc& as = g_areas[src];
  if (as.lastCapture == g_clock && as.lastCapture >= 0) return;  // once per frame
  if (!force && as.lastCapture >= 0 && g_clock - as.lastCapture < 1.0 / 60.0) return;
  Ghost g;
  g.key = src;
  g.t = g_clock;
  g.area = true;
  g.strike = strike;
  g.col = strike ? EnemyHitboxColor() : Color(Cat::Area);
  Sink s{&g.lines, g.col};
  uint32_t f = Flags(src);
  bool ok = false, hurting = false;
  if (f & kExplosion) {
    ok = ExplosionLines(s, src, hurting, g.labelAt, g.label);
    if (ok && !hurting) g.minLife = 0.25f;  // a one-tick explosion: visible for a moment even at "Keep on screen" 0
  } else if (f & kRadialDamager) {
    // DVRadialDamager.DamageTick: m_StrikeVolume.IntersectCheck(Location, Rotation) - a capsule standing up from the
    // location (Radius = fRadius, Length = Height, pitch offset 90), every m_fTickTime while it lives
    Vec loc{};
    int rot[3] = {0, 0, 0};
    game::Field fr = game::FieldOf(src, "Rotation");
    uintptr_t vol = GetObj(src, "m_StrikeVolume");
    if (vol && ActorLoc(src, loc) && fr.ok() && util::SafeRead(src + fr.off, rot, 12)) {
      ok = VolumeLines(s, vol, loc, rot);
      hurting = true;
      if (uintptr_t par = GetObj(src, "m_Parameters")) as.hold = std::max(0.1f, GetFloat(par, "m_fTickTime") * 1.5f + 0.05f);
      g.labelAt = loc + Vec{0, 0, GetFloat(vol, "Length") + GetFloat(vol, "Radius")};
      g.label = ParamsName(GetObj(src, "m_Parameters"));
      if (g.label.empty()) g.label = "Damage zone";
    }
  }
  else if (f & kEnvAttacker) {
    // DVEnvironmentAttackerBase: m_DamageCylinder touches what it hurts; minions only while m_StrikeAllowed
    uintptr_t cyl = GetObj(src, "m_DamageCylinder");
    Vec loc{};
    float r = cyl ? GetFloat(cyl, "CollisionRadius") : 0, h = cyl ? GetFloat(cyl, "CollisionHeight") : 0;
    if (r > 0 && h > 0 && r < 20000 && h < 20000 && ActorLoc(src, loc)) {
      hurting = !game::FieldOf(src, "m_StrikeAllowed").ok() || GetBool(src, "m_StrikeAllowed");
      Sink cs = s;
      if (!hurting) cs.col = WithAlpha(s.col, 0.35f);
      Cylinder(cs, loc, r, h);
      ok = true;
      g.labelAt = loc + Vec{0, 0, h};
      std::string cn = ue3::ClassNameOf(src);
      if (cn.rfind("DVEnvironmentAttacker", 0) == 0) cn = cn.substr(21);
      g.label = "Level attack " + cn + (hurting ? "" : " (not yet)");
      g.minLife = 0.05f;
    }
  }
  if (!ok) return;
  as.lastCapture = g_clock;
  as.active = hurting;
  g_ghosts.push_back(std::move(g));
  if (g_ghosts.size() > 800) g_ghosts.pop_front();
}

void AddMarker(Vec p, bool dante) {
  for (const Marker& m : g_markers)
    if (g_clock - m.t < 0.1 && Len(m.p - p) < 8) return;  // the same hit reported twice
  g_markers.push_back({p, g_clock, dante});
  if (g_markers.size() > 200) g_markers.pop_front();
}

// Middle of a character's mesh bounds (chest height), else its location.
Vec MidOf(uintptr_t actor) {
  Vec p{};
  ActorLoc(actor, p);
  if (uintptr_t mesh = GetObj(actor, "Mesh")) {
    Vec o{};
    if (ReadAt(mesh, "Bounds", o) && Len(o - p) < 1000) p = o;
  }
  return p;
}

// Every hit ends in the victim's NTCombat_Nucleus.ContactInternal. Hits that came from a strike volume or a
// projectile were seen just before (Callback_Contacted / StrikeCallback in the same frame); the others are
// "direct": Ebony & Ivory at a locked target, grabs, some special moves. They have no hitbox: a line from the
// attacker to the victim shows them.
void OnContact(uintptr_t nucleus, uintptr_t contact, bool markers, bool hitbox) {
  uintptr_t attacker = GetObj(contact, "OriginatorActor"), victim = GetObj(nucleus, "Owner");
  if (!victim) return;
  Vec p{};
  bool point = GetBool(contact, "bContactPointActive") && ReadAt(contact, "ContactPointOnContactee", p);
  bool direct = !(g_lastVolumeHit.t == g_clock && g_lastVolumeHit.owner == attacker);
  if (markers && (point || direct)) AddMarker(point ? p : MidOf(victim), IsDante(attacker));
  if (!hitbox || !direct || !attacker || attacker == victim) return;
  uintptr_t minion = GetObj(contact, "OriginatorMinion");
  if (minion && ue3::IsObject(minion) && IsMundusBlow(minion)) return;  // its sphere is drawn
  Ghost g;
  g.key = contact;
  g.t = g_clock;
  g.col = IsDante(attacker) ? Color(Cat::Hitbox) : EnemyHitboxColor();
  Vec a = MidOf(attacker), b = point ? p : MidOf(victim);
  Sink s{&g.lines, g.col};
  s.L(a, b);
  Xf id;
  Box(s, id, b, {6, 6, 6});
  std::string style = game::GetName(contact, "StyleDisplayName");
  g.label = (style.empty() ? std::string("Direct hit") : style) + " (no hitbox)";
  g.labelAt = b;
  g.minLife = 0.4f;
  g_ghosts.push_back(std::move(g));
}

// ------------------------------------------------------------------ hit audit (Dev / autorun "vis audit")
// Every hit (ContactInternal) and every TakeDamage outside a contact: what dealt it (the ProcessEvent calls in
// progress: ticks, timers, callbacks of the source object) and whether a shape was on screen for it. Finds damage
// sources that Visuals does not draw yet.
struct AuditRow {
  int hits = 0, shape = 0, line = 0;
  std::string example;
};
std::map<std::string, AuditRow> g_audit;
std::atomic<bool> g_auditOn{false};
std::unordered_set<uintptr_t> g_shapeNow;  // source objects with a shape on screen this frame (areas, lasers...)
int g_auditTakeDamage = -1;

std::string StackSig(int from, int frames) {
  std::string s;
  int d = engine::EventDepth();
  for (int i = from, n = 0; i < d && n < frames; ++i, ++n) {
    engine::EventFrame fr = engine::EventAt(i);
    s += (n ? " < " : "") + ue3::ClassNameOf((uintptr_t)fr.self) + "." + ue3::ObjName((uintptr_t)fr.fn);
  }
  return s;
}
// Any call in progress belongs to an object we draw a shape for now.
bool StackHasShape() {
  int d = engine::EventDepth();
  for (int i = 0; i < d; ++i) {
    uintptr_t s = (uintptr_t)engine::EventAt(i).self;
    auto a = g_areas.find(s);
    if (g_strikes.count(s) || g_projectiles.count(s) || g_shapeNow.count(s) ||
        (a != g_areas.end() && g_clock - a->second.lastCapture < 0.05))
      return true;
  }
  return false;
}
void AuditHit(uintptr_t nucleus, uintptr_t contact, bool direct) {
  uintptr_t attacker = GetObj(contact, "OriginatorActor"), victim = GetObj(nucleus, "Owner");
  uintptr_t minion = GetObj(contact, "OriginatorMinion"), dmgType = GetObj(contact, "DamageType");
  auto am = minion ? g_areas.find(minion) : g_areas.end();
  bool shape = !direct || StackHasShape() || (am != g_areas.end() && am->second.lastCapture == g_clock);
  // not damage: the tool's own Kill all (no game event in progress), contacts that only check for a parry
  const char* kind = engine::EventDepth() <= 1 ? "tool/native " : GetFloat(contact, "DamageAmount") <= 0 ? "no damage " : "";
  std::string key = std::string(kind) + (IsDante(victim) ? "on Dante" : "on enemy") + " | " +
                    (attacker ? ue3::ClassNameOf(attacker) : "none") + " | " + StackSig(1, 2) + " | dmg " +
                    (dmgType ? ue3::ObjName(dmgType) : "-") + " | minion " + (minion ? ue3::ClassNameOf(minion) : "-");
  AuditRow& r = g_audit[key];
  ++r.hits;
  if (shape) ++r.shape;
  else if (direct && g_on[(int)Cat::Hitbox]) ++r.line;
  if (r.hits == 1) {
    r.example = game::GetStr(contact, "DefinitionPathName");
    LOG("visuals: audit NEW %s [%s] def %s | stack %s | dmg %.0f", shape ? "shape" : "NO SHAPE", key.c_str(),
        r.example.c_str(), StackSig(1, 6).c_str(), GetFloat(contact, "DamageAmount"));
  }
}
void AuditTakeDamage(uintptr_t self) {
  int d = engine::EventDepth();
  for (int i = 1; i < d; ++i)
    if (ue3::ObjNameIndex((uintptr_t)engine::EventAt(i).fn) == g_names.contact) return;  // part of a contact
  std::string key = "TakeDamage | " + ue3::ClassNameOf(self) + " | " + StackSig(1, 3);
  AuditRow& r = g_audit[key];
  if (++r.hits == 1) LOG("visuals: audit NEW NO SHAPE [%s]", key.c_str());
}

// ------------------------------------------------------------------ triggers
// A streaming action this many script nodes after the trigger still makes it a loading zone; farther ones are the
// tail of long scripts (the rest of the level hangs on some triggers).
constexpr int kStreamMaxDepth = 12;

// Name of a streaming level for labels: the package name without the map's prefix ("Ch2_Hall1_Geom" -> "Hall1_Geom").
// Parts of one room come as Hall1 / Hall1_Geom / Hall1_CMBT: the label shows the room once ("Hall1").
std::string LevelLabel(std::string n) {
  size_t u = n.find('_');
  if (u != std::string::npos && u <= 5 && u + 1 < n.size() && (n[0] == 'C' || n[0] == 'c')) n = n.substr(u + 1);
  for (const char* suf : {"_geom", "_cmbt", "_combat", "_dl", "_audio", "_kismet", "_bg"}) {
    size_t l = strlen(suf);
    if (n.size() > l + 1) {
      std::string tail = n.substr(n.size() - l);
      std::transform(tail.begin(), tail.end(), tail.begin(), [](unsigned char c) { return (char)tolower(c); });
      if (tail == suf) {
        n.resize(n.size() - l);
        break;
      }
    }
  }
  return n;
}
std::string JoinLevels(const std::vector<std::string>& v, size_t max = 3) {
  std::vector<std::string> rooms;
  for (const std::string& n : v) {
    std::string r = LevelLabel(n);
    if (std::find(rooms.begin(), rooms.end(), r) == rooms.end()) rooms.push_back(r);
  }
  std::string s;
  for (size_t i = 0; i < rooms.size() && i < max; ++i) s += (i ? ", " : "") + rooms[i];
  if (rooms.size() > max) s += " +" + std::to_string(rooms.size() - max);
  return s;
}
// What a level streaming action of the level script loads / unloads. input: the action's input link the script
// fires (0 = Load / Make visible, 1 = Unload / Hide).
void StreamTargets(uintptr_t op, int input, std::vector<std::string>& loads, std::vector<std::string>& unloads) {
  std::vector<std::string>& out = input == 1 ? unloads : loads;
  auto add = [&](std::string n) {
    if (!n.empty() && n != "None" && std::find(out.begin(), out.end(), n) == out.end()) out.push_back(n);
  };
  auto one = [&](uintptr_t lvl, const ue3::FNameRaw& nm) {
    std::string n = lvl && ue3::IsObject(lvl) ? game::GetName(lvl, "PackageName") : "";
    add(n.empty() ? ue3::NameOf(nm) : n);
  };
  ue3::TArrayRaw arr{};
  if (ReadArr(op, "Levels", arr)) {  // SeqAct_MultiLevelStreaming: LevelStreamingNameCombo { Level, LevelName } (0xC)
    for (int i = 0; i < arr.num && i < 64; ++i) {
      ue3::FNameRaw nm{};
      util::Read(arr.data + i * 0xC + 4, nm);
      one(util::ReadOr<uintptr_t>(arr.data + i * 0xC), nm);
    }
    return;
  }
  ue3::FNameRaw nm{};
  bool hasName = ReadAt(op, "LevelName", nm);
  if (hasName || game::FieldOf(op, "Level").ok()) {  // SeqAct_LevelStreaming / SeqAct_LevelVisibility
    one(GetObj(op, "Level"), nm);
    return;
  }
  if (ReadAt(op, "MainLevelName", nm)) {  // SeqAct_PrepareMapChange
    add(ue3::NameOf(nm));
    if (ReadArr(op, "InitiallyLoadedSecondaryLevelNames", arr))
      for (int i = 0; i < arr.num && i < 64; ++i)
        if (util::Read(arr.data + i * 8, nm)) add(ue3::NameOf(nm));
  }
}

// What a Kismet event leads to: breadth-first through output links, sub-sequences and remote events; the
// nearest arena / cutscene action decides; else a level streaming action near the start makes it a loading zone.
// loads: for a loading zone, what it streams ("loads Hall1_Geom, Hall2_Geom; unloads Foyer_Geom").
TKind Classify(uintptr_t ev, std::string& path, std::vector<std::string>* visited = nullptr,
               std::string* loads = nullptr) {
  struct Node {
    uintptr_t op;
    int d, input;
  };
  std::deque<Node> q{{ev, 0, 0}};
  std::unordered_set<uintptr_t> seen{ev};
  std::vector<std::string> in, out;  // streaming actions on the way: levels loaded / unloaded
  int streamDepth = -1, streamActs = 0;
  std::string streamClass;
  auto push = [&](uintptr_t op, int d, int input = 0) {
    if (op && d < 40 && seen.size() < 600 && seen.insert(op).second && ue3::IsObject(op)) q.push_back({op, d, input});
  };
  auto pushOutputs = [&](uintptr_t op, int d) {
    ue3::TArrayRaw outs{};
    if (!ReadArr(op, "OutputLinks", outs)) return;
    for (int i = 0; i < outs.num && i < 32; ++i) {
      ue3::TArrayRaw links{};  // SeqOpOutputLink (0x38): Links TArray<SeqOpOutputInputLink (8)> first
      if (!util::Read(outs.data + i * 0x38, links) || links.num <= 0 || links.num > 64) continue;
      for (int k = 0; k < links.num; ++k)  // SeqOpOutputInputLink { LinkedOp, InputLinkIdx }
        push(util::ReadOr<uintptr_t>(links.data + k * 8), d + 1, util::ReadOr<int>(links.data + k * 8 + 4));
    }
  };
  // An arena or a cutscene wins over loading: that is what the player plans around, and many of them stream the
  // next rooms on the way. The path keeps the fact (Dev list).
  auto note = [&] { return streamActs ? " (+ streaming at depth " + std::to_string(streamDepth) + ")" : std::string(); };
  while (!q.empty()) {
    auto [op, d, input] = q.front();
    q.pop_front();
    if (visited) visited->push_back(ue3::ClassNameOf(op));
    uint32_t f = Flags(op);
    if (f & kArena) {
      path = ue3::ClassNameOf(op) + note();
      return TKind::Arena;
    }
    if (f & kCutscene) {
      path = ue3::ClassNameOf(op) + note();
      return TKind::Cutscene;
    }
    if ((f & kStreamAct) && d <= kStreamMaxDepth) {
      if (!streamActs++) streamDepth = d, streamClass = ue3::ClassNameOf(op);
      StreamTargets(op, input, in, out);
    }
    if (f & kInterp) {
      uintptr_t data = GetObj(op, "InterpData");
      ue3::TArrayRaw groups{};
      if (data && ReadArr(data, "InterpGroups", groups))
        for (int i = 0; i < groups.num && i < 128; ++i)
          if (Flags(util::ReadOr<uintptr_t>(groups.data + i * 4)) & kDirector) {
            path = "matinee with camera cuts " + ue3::ObjName(op) + note();
            return TKind::Cutscene;
          }
    }
    if (f & kSequence) {  // into a sub-sequence: its "Sequence Activated" events
      ue3::TArrayRaw objs{};
      if (op != ev && ReadArr(op, "SequenceObjects", objs))
        for (int i = 0; i < objs.num && i < 4000; ++i) {
          uintptr_t o = util::ReadOr<uintptr_t>(objs.data + i * 4);
          if (o && (Flags(o) & kSeqActivated)) push(o, d + 1);
        }
    }
    if (f & kFinishSequence) pushOutputs(GetObj(op, "ParentSequence"), d);  // back out to the parent's outputs
    if (f & kActivateRemote) {
      ue3::FNameRaw n{};
      if (ReadAt(op, "EventName", n)) {
        auto range = g_scan.remote.equal_range(n.index);
        for (auto it = range.first; it != range.second; ++it) push(it->second, d + 1);
      }
    }
    pushOutputs(op, d);
  }
  if (streamActs) {
    path = streamClass + " at depth " + std::to_string(streamDepth) + " (" + std::to_string(streamActs) +
           " streaming actions)";
    if (loads) {
      loads->clear();
      if (!in.empty()) *loads = "loads " + JoinLevels(in);
      if (!out.empty()) *loads += (loads->empty() ? "" : "; ") + ("unloads " + JoinLevels(out));
    }
    return TKind::Loading;
  }
  path = "nothing found in " + std::to_string(seen.size()) + " script nodes";
  return TKind::Other;
}

// The levels that are loaded and visible now: the persistent level + visible streaming levels.
std::unordered_set<uintptr_t> VisibleLevels(const game::World& w) {
  std::unordered_set<uintptr_t> out;
  if (!w.world) return out;
  out.insert(ue3::ObjOuter(w.world));
  ue3::TArrayRaw a{};
  if (ReadArr(w.world, "StreamingLevels", a))
    for (int i = 0; i < a.num && i < 512; ++i) {
      uintptr_t ls = util::ReadOr<uintptr_t>(a.data + i * 4);
      if (!ue3::IsObject(ls) || !GetBool(ls, "bIsVisible")) continue;
      if (uintptr_t lvl = GetObj(ls, "LoadedLevel")) out.insert(lvl);
    }
  return out;
}

// GObjects walk in slices (~25k objects per frame), then classification of the touch events found.
void ScanTick(const game::World& w) {
  ULONGLONG now = GetTickCount64();
  if (!g_scan.running) {
    if (now < g_nextScan) return;
    g_scan = Scan{};
    g_scan.running = true;
  }
  int n = ue3::NumObjects();
  int end = std::min(n, g_scan.next + 25000);
  for (int i = g_scan.next; i < end; ++i) {
    uintptr_t o = ue3::Object(i);
    if (!o) continue;
    uint32_t f = Flags(o);
    if (!(f & (kSequenceEvent | kWall | kPainVolume | kStreamVol))) continue;
    if (ue3::ObjName(o).rfind("Default__", 0) == 0) continue;
    if (f & kWall) g_scan.walls.push_back(o);
    if (f & kPainVolume) g_scan.pains.push_back(o);
    if (f & kStreamVol) g_scan.streamVols.push_back(o);
    if (f & kTouchEvent) g_scan.events.push_back(o);
    if (f & kRemoteEvent) {
      ue3::FNameRaw nm{};
      if (ReadAt(o, "EventName", nm)) g_scan.remote.insert({nm.index, o});
    }
  }
  g_scan.next = end;
  if (end < n) return;
  g_scan.running = false;
  g_nextScan = now + 3000;  // streaming levels come and go: look again every few seconds

  std::unordered_set<uintptr_t> levels = VisibleLevels(w);
  g_walls.clear();
  for (uintptr_t a : g_scan.walls)
    if (game::Alive(a) && levels.count(ue3::ObjOuter(a))) g_walls.push_back(a);
  size_t oldPains = g_pains.size();
  g_pains.clear();
  for (uintptr_t a : g_scan.pains)
    if (game::Alive(a) && levels.count(ue3::ObjOuter(a))) g_pains.push_back(a);
  if (g_pains.size() != oldPains) LOG("visuals: %zu pain volumes on %s", g_pains.size(), w.map.c_str());
  std::vector<Trigger> out;
  for (uintptr_t ev : g_scan.events) {
    uintptr_t orig = GetObj(ev, "Originator");
    if (!orig || !game::Alive(orig) || GetBool(orig, "bDeleteMe") || !levels.count(ue3::ObjOuter(orig))) continue;
    Trigger t;
    t.ev = ev;
    t.orig = orig;
    // keep the classification of triggers we already know (the level script does not change)
    auto old = std::find_if(g_triggers.begin(), g_triggers.end(), [&](const Trigger& x) { return x.ev == ev; });
    if (old != g_triggers.end()) {
      t.kind = old->kind;
      t.path = old->path;
      t.loads = old->loads;
    } else {
      t.kind = Classify(ev, t.path, nullptr, &t.loads);
    }
    std::string name = game::GetStr(ev, "ObjComment");
    if (name.empty()) name = ue3::ObjName(orig);
    // an encounter starts the fight; wave actions add enemies to a fight (often a later part of the same arena)
    const char* kind = t.kind == TKind::Cutscene                                      ? "Cutscene"
                       : t.kind == TKind::Arena && t.path.find("Wave") != std::string::npos ? "Arena wave"
                       : t.kind == TKind::Arena                                         ? "Arena"
                       : t.kind == TKind::Loading                                       ? "Loading"
                                                                                        : "Trigger";
    // loading zones: what they load / unload, when the script names it
    t.label = std::string(kind) + ": " + (t.kind == TKind::Loading && !t.loads.empty() ? Shorten(t.loads, 70) : Shorten(name, 36));
    out.push_back(std::move(t));
  }
  if (out.size() != g_triggers.size()) LOG("visuals: %zu level triggers on %s", out.size(), w.map.c_str());
  g_triggers = std::move(out);

  // LevelStreamingVolumes: the engine streams their levels in while the view point is inside (not a script trigger)
  std::vector<StreamVol> vols;
  int whole = 0;
  for (uintptr_t a : g_scan.streamVols) {
    if (!game::Alive(a) || GetBool(a, "bDeleteMe") || !levels.count(ue3::ObjOuter(a))) continue;
    if (std::any_of(g_triggers.begin(), g_triggers.end(), [&](const Trigger& t) { return t.orig == a; })) continue;
    // volumes over the whole map (lights, sound, cutscene sets kept loaded everywhere) are not a passage: skipped
    struct {
      Vec o, e;
      float r;
    } bd{};
    uintptr_t comp = GetObj(a, "CollisionComponent");
    if (comp && ReadAt(comp, "Bounds", bd) && std::max({bd.e.x, bd.e.y, bd.e.z}) > 50000) {
      ++whole;
      continue;
    }
    StreamVol v;
    v.vol = a;
    std::vector<std::string> names;
    ue3::TArrayRaw ls{};
    if (ReadArr(a, "StreamingLevels", ls))
      for (int i = 0; i < ls.num && i < 64; ++i) {
        uintptr_t l = util::ReadOr<uintptr_t>(ls.data + i * 4);
        if (!l || !ue3::IsObject(l)) continue;
        v.levels.push_back(l);
        std::string n = game::GetName(l, "PackageName");
        if (!n.empty()) names.push_back(n);
      }
    v.label = "Loading: " + (names.empty() ? Shorten(ue3::ObjName(a), 36) : JoinLevels(names));
    vols.push_back(std::move(v));
  }
  if (vols.size() != g_streamVols.size())
    LOG("visuals: %zu level streaming volumes on %s (+%d over the whole map, not drawn)", vols.size(), w.map.c_str(), whole);
  g_streamVols = std::move(vols);
}

// Grid lines on one flat face (points of a convex polygon in local space, normal n): lines every ~1 m along the
// face's horizontal and vertical directions, clipped to the face.
void FaceGrid(const std::vector<Vec>& pts, Vec n, std::vector<std::pair<Vec, Vec>>& out) {
  Vec u = std::fabs(n.z) < 0.7f ? Norm(Cross(Vec{0, 0, 1}, n)) : Norm(Vec{1, 0, 0} - n * n.x);
  Vec v = Cross(n, u);
  float d = Dot(n, pts[0]);
  using P2 = std::pair<float, float>;
  std::vector<P2> p2;
  for (const Vec& p : pts) p2.push_back({Dot(p, u), Dot(p, v)});
  // convex hull (monotone chain): the face's outline, whatever order its triangles came in
  std::sort(p2.begin(), p2.end());
  p2.erase(std::unique(p2.begin(), p2.end()), p2.end());
  if (p2.size() < 3) return;
  auto cross = [](const P2& o, const P2& a, const P2& b) {
    return (a.first - o.first) * (b.second - o.second) - (a.second - o.second) * (b.first - o.first);
  };
  std::vector<P2> h(2 * p2.size());
  size_t k = 0;
  for (size_t i = 0; i < p2.size(); ++i) {
    while (k >= 2 && cross(h[k - 2], h[k - 1], p2[i]) <= 0) --k;
    h[k++] = p2[i];
  }
  for (size_t i = p2.size() - 1, t = k + 1; i > 0; --i) {
    while (k >= t && cross(h[k - 2], h[k - 1], p2[i - 1]) <= 0) --k;
    h[k++] = p2[i - 1];
  }
  h.resize(k - 1);
  if (h.size() < 3) return;
  auto to3 = [&](float x, float y) { return n * d + u * x + v * y; };
  for (int axis = 0; axis < 2; ++axis) {
    float lo = FLT_MAX, hi = -FLT_MAX;
    for (const P2& q : h) {
      float c = axis ? q.second : q.first;
      lo = std::min(lo, c);
      hi = std::max(hi, c);
    }
    float step = std::max(100.0f, (hi - lo) / 40.0f);  // 1 m, at most ~40 lines across a face
    for (float c = std::ceil((lo + 5) / step) * step; c < hi - 5; c += step) {
      float t0 = FLT_MAX, t1 = -FLT_MAX;
      for (size_t e = 0; e < h.size(); ++e) {
        const P2& a = h[e];
        const P2& b = h[(e + 1) % h.size()];
        float ac = axis ? a.second : a.first, bc = axis ? b.second : b.first;
        if ((ac - c) * (bc - c) > 0 || ac == bc) continue;
        float t = (c - ac) / (bc - ac);
        float o = axis ? a.first + (b.first - a.first) * t : a.second + (b.second - a.second) * t;
        t0 = std::min(t0, o);
        t1 = std::max(t1, o);
      }
      if (t1 - t0 < 1) continue;
      if (axis) out.push_back({to3(t0, c), to3(t1, c)});
      else out.push_back({to3(c, t0), to3(c, t1)});
    }
  }
}

const ConvexShape& ConvexOf(uintptr_t brush) {
  auto it = g_convex.find(brush);
  if (it != g_convex.end()) return it->second;
  ConvexShape shape;
  game::Field g = game::FieldOf(brush, "BrushAggGeom");
  ue3::TArrayRaw cv{};
  if (g.ok() && util::Read(brush + g.off + 0x24, cv) && cv.num > 0 && cv.num < 64 && cv.data) {
    for (int e = 0; e < cv.num; ++e) {
      // KConvexElem (0x64): VertexData TArray<Vector> +0, FaceTriData TArray<int> +0x18
      ue3::TArrayRaw vs{}, tris{};
      uintptr_t p = cv.data + e * 0x64;
      if (!util::Read(p, vs) || !util::Read(p + 0x18, tris) || vs.num <= 0 || vs.num > 4096 || tris.num % 3 || tris.num > 30000) continue;
      std::vector<Vec> v(vs.num);
      std::vector<int> idx(tris.num);
      if (!util::SafeRead(vs.data, v.data(), v.size() * 12) || !util::SafeRead(tris.data, idx.data(), idx.size() * 4)) continue;
      // keep only edges between faces that are not coplanar (no triangle diagonals); group triangles into faces
      std::map<std::pair<int, int>, std::vector<Vec>> normals;
      struct Face {
        Vec n;
        float d;
        std::vector<Vec> pts;
      };
      std::vector<Face> faces;
      for (size_t t = 0; t + 2 < idx.size(); t += 3) {
        int a = idx[t], b = idx[t + 1], c = idx[t + 2];
        if (a < 0 || b < 0 || c < 0 || a >= vs.num || b >= vs.num || c >= vs.num) continue;
        Vec nrm = Norm(Cross(v[b] - v[a], v[c] - v[a]));
        for (auto [i, j] : {std::pair{a, b}, std::pair{b, c}, std::pair{c, a}}) normals[{std::min(i, j), std::max(i, j)}].push_back(nrm);
        float dist = Dot(nrm, v[a]);
        auto fc = std::find_if(faces.begin(), faces.end(),
                               [&](const Face& x) { return Dot(x.n, nrm) > 0.999f && std::fabs(x.d - dist) < 1; });
        if (fc == faces.end()) {
          faces.push_back({nrm, dist, {}});
          fc = faces.end() - 1;
        }
        for (int i : {a, b, c}) fc->pts.push_back(v[i]);
      }
      for (auto& [k, ns] : normals)
        if (ns.size() != 2 || Dot(ns[0], ns[1]) < 0.999f) {
          shape.edges.push_back({v[k.first], v[k.second]});
          shape.round.push_back(ns.size() == 2 && Dot(ns[0], ns[1]) > 0.9f);
        }
      Vec mid{};
      for (const Vec& p : v) mid = mid + p * (1.0f / v.size());
      shape.hulls.emplace_back();
      for (const Face& fc : faces)
        shape.hulls.back().push_back({fc.pts[0], Dot(fc.n, fc.pts[0] - mid) < 0 ? fc.n * -1.0f : fc.n});
      for (const Face& fc : faces) {
        int first = (int)shape.grid.size();
        FaceGrid(fc.pts, fc.n, shape.grid);
        if ((int)shape.grid.size() > first) shape.gridFaces.push_back({first, (int)shape.grid.size()});
      }
    }
  }
  return g_convex[brush] = std::move(shape);
}

// A pain volume that is an attack: it hurts Dante's last-second-evade double too, so it can be evaded.
bool IsAttackPain(uintptr_t vol) {
  static std::unordered_map<uintptr_t, bool> known;
  static unsigned gen = ~0u;
  if (gen != game::W().gen) known.clear(), gen = game::W().gen;
  auto it = known.find(vol);
  if (it != known.end()) return it->second;
  bool yes = false;
  ue3::TArrayRaw l{};
  if (ReadArr(vol, "IncludeClasses", l))
    for (int i = 0; i < l.num && i < 32; ++i) {
      uintptr_t c = util::ReadOr<uintptr_t>(l.data + i * 4);
      yes |= c && ue3::IsObject(c) && ue3::ObjName(c) == "DVCombat_LastSecondEvadeCollisionProxy";
    }
  return known[vol] = yes;
}

// Shape of a trigger / wall actor: its collision component (cylinder / brush), else its bounds. fade: the farther
// from the camera, the fainter (walls of other rooms show through the near ones otherwise).
// grid: the 1 m grid on the faces too (walls nearer than 25 m). gridNear (triggers): only the grid lines within
// 25 m of the camera, fading out toward that distance - loading zones are whole rooms, their full grid would be
// thousands of lines.
bool DrawVolume(const Sink& sink, uintptr_t actor, const game::Pov& cam, float maxDist, Vec& top, bool fade,
                bool grid, bool gridNear, bool outline) {
  uintptr_t comp = GetObj(actor, "CollisionComponent");
  if (!comp) return false;
  // PrimitiveComponent.Bounds = BoxSphereBounds { Origin, BoxExtent, SphereRadius }
  struct {
    Vec o, e;
    float r;
  } bounds;
  if (!ReadAt(comp, "Bounds", bounds) || bounds.r <= 0 || bounds.r > 200000) return false;
  if (!InRange(cam, bounds.o, maxDist, bounds.r)) return false;
  top = bounds.o + Vec{0, 0, bounds.e.z};
  Sink s = sink;
  float dist = std::max(0.0f, Len(bounds.o - cam.loc) - bounds.r);
  if (fade) s.col = WithAlpha(sink.col, std::clamp(1.0f - 0.85f * dist / std::max(maxDist, 1.0f), 0.15f, 1.0f));
  uint32_t f = Flags(comp);
  if (f & kCylinderComp) {
    float h = GetFloat(comp, "CollisionHeight"), r = GetFloat(comp, "CollisionRadius");
    Vec loc{};
    ActorLoc(actor, loc);
    Cylinder(s, loc, r, h);
    return true;
  }
  if (f & kBrushComp) {
    float m[16];
    game::Field lf = game::FieldOf(comp, "LocalToWorld");
    const ConvexShape& shape = ConvexOf(comp);
    if (!shape.edges.empty() && lf.ok() && util::SafeRead(comp + lf.off, m, sizeof m)) {
      Xf t2 = FromMatrix(m);
      for (size_t i = 0; i < shape.edges.size(); ++i)
        if (!outline || !shape.round[i] || i % 6 == 0) s.L(t2.P(shape.edges[i].first), t2.P(shape.edges[i].second));
      if (grid && dist < 2500) {
        Sink gs = s;
        gs.col = WithAlpha(s.col, 0.45f);
        if (!gridNear) {
          for (auto& [a, b] : shape.grid) gs.L(t2.P(a), t2.P(b));
        } else {
          WorldGrid& wg = g_worldGrid[comp];
          if (memcmp(wg.m, m, sizeof m) != 0 || wg.lines.size() != shape.grid.size()) {
            memcpy(wg.m, m, sizeof m);
            wg.lines.clear();
            wg.faces.clear();
            for (auto& [a, b] : shape.grid) wg.lines.push_back({t2.P(a), t2.P(b)});
            for (auto [first, last] : shape.gridFaces) {
              WorldGrid::FaceBox fb{wg.lines[first].first, wg.lines[first].first, first, last};
              for (int i = first; i < last; ++i)
                for (Vec p : {wg.lines[i].first, wg.lines[i].second}) {
                  fb.lo = {std::min(fb.lo.x, p.x), std::min(fb.lo.y, p.y), std::min(fb.lo.z, p.z)};
                  fb.hi = {std::max(fb.hi.x, p.x), std::max(fb.hi.y, p.y), std::max(fb.hi.z, p.z)};
                }
              wg.faces.push_back(fb);
            }
          }
          const Vec c = cam.loc;
          for (const WorldGrid::FaceBox& fb : wg.faces) {
            Vec q{std::clamp(c.x, fb.lo.x, fb.hi.x), std::clamp(c.y, fb.lo.y, fb.hi.y), std::clamp(c.z, fb.lo.z, fb.hi.z)};
            if (Len(q - c) > 2500) continue;  // the whole face is far
            for (int i = fb.first; i < fb.last; ++i) {
              const Vec &pa = wg.lines[i].first, &pb = wg.lines[i].second;
              Vec ab = pb - pa;  // distance from the camera to the segment
              float l2 = Dot(ab, ab), k = l2 > 1e-3f ? std::clamp(Dot(c - pa, ab) / l2, 0.0f, 1.0f) : 0.0f;
              float d = Len(pa + ab * k - c);
              if (d > 2500) continue;
              gs.col = WithAlpha(s.col, 0.45f * std::min(1.0f, 1.6f * (1.0f - d / 2500)));
              gs.L(pa, pb);
            }
          }
        }
      }
      return true;
    }
  }
  Xf id;
  Box(s, id, bounds.o, bounds.e);
  return true;
}

void Publish(std::shared_ptr<Frame> f, const Stats& st) {
  {
    std::lock_guard<std::mutex> lk(g_frameMu);
    g_frame = std::move(f);
  }
  std::lock_guard<std::mutex> lk(g_statMu);
  float drawMs = g_stats.drawMs;
  int hidden = g_stats.labelsHidden;
  g_stats = st;
  g_stats.drawMs = drawMs;
  g_stats.labelsHidden = hidden;
}

bool AnyOn() {
  for (int i = 0; i < kCats; ++i)
    if (g_on[i]) return true;
  return false;
}

void ClearWorld() {
  g_assets.clear();
  g_boneIdx.clear();
  g_ghosts.clear();
  g_strikes.clear();
  g_projectiles.clear();
  g_areas.clear();
  g_ballistics.clear();
  g_envAttackers.clear();
  g_attackActors.clear();
  g_charges.clear();
  g_markers.clear();
  g_triggers.clear();
  g_streamVols.clear();
  g_inVol.clear();
  g_levelState.clear();
  g_walls.clear();
  g_pains.clear();
  g_trigCount.clear();
  g_fired.clear();
  g_convex.clear();
  g_worldGrid.clear();
  g_scan = Scan{};
  g_nextScan = 0;
}

}  // namespace

// ------------------------------------------------------------------ public
uint32_t Color(Cat c) {
  switch (c) {
    case Cat::Enemy: return Rgba(255, 150, 40);
    case Cat::Player: return Rgba(70, 200, 255);
    case Cat::Hitbox: return Rgba(255, 80, 210);  // Dante's attacks
    case Cat::HitMarker: return Rgba(255, 255, 255);
    case Cat::Cutscene: return Rgba(175, 120, 255);
    case Cat::Arena: return Rgba(70, 235, 100);
    case Cat::OtherTrigger: return Rgba(175, 175, 175);
    case Cat::Walls: return Rgba(255, 225, 40);
    case Cat::Area: return Rgba(0, 235, 200);   // explosions & damage zones: teal
    case Cat::Hazard: return Rgba(185, 255, 60);  // level hazards: lime
    case Cat::Loading: return Rgba(60, 100, 255);  // loading zones: royal blue (Dante's body is light sky blue)
    default: return Rgba(255, 255, 255);
  }
}
uint32_t EnemyHitboxColor() { return Rgba(255, 50, 50); }
uint32_t HitOnDanteColor() { return Rgba(255, 130, 130); }

void SetOn(Cat c, bool on) { g_on[(int)c] = on; }
bool On(Cat c) { return g_on[(int)c]; }
void SetMoveCapsule(bool enemies, bool on) { g_moveCapsule[enemies ? 0 : 1] = on; }
void SetLinger(float s) { g_linger = std::clamp(s, 0.0f, 3.0f); }
void SetAreaLinger(float s) { g_areaLinger = std::clamp(s, 0.0f, 10.0f); }
void SetWallGrid(bool on) { g_wallGrid = on; }
void SetOcclusionLive(bool ok) { g_occLive = ok; }
bool OcclusionLive() { return g_occLive; }
Occluded& OccludedLines() { return g_occ; }
void SetGroupVisible(uint32_t group, bool v) { g_groupVisible[group] = v; }
void SetOccludeAll(bool on) { g_occludeAll = on; }
void SetDepthTestPlane(float m) { g_testPlane = m; }
bool LastCamera(game::Pov& out) {
  out = g_lastCam;
  return g_lastCamOk;
}

Options GetOptions() { return Opt(); }
void SetOptions(const Options& o) {
  Options c = o;
  c.maxDistance = std::clamp(c.maxDistance, 5.0f, 200.0f);
  c.thickness = std::clamp(c.thickness, 1.0f, 5.0f);
  std::lock_guard<std::mutex> lk(g_optMu);
  g_opt = c;
}
void LoadJson(const nlohmann::json& j) {
  Options o;
  o.labels = j.value("labels", o.labels);
  o.maxDistance = j.value("max_distance", o.maxDistance);
  o.thickness = j.value("thickness", o.thickness);
  o.occlude = j.value("occlude", o.occlude);
  o.triggerGrid = j.value("trigger_grid", o.triggerGrid);
  SetOptions(o);
}
nlohmann::json SaveJson() {
  Options o = Opt();
  return {{"labels", o.labels}, {"max_distance", o.maxDistance}, {"thickness", o.thickness}, {"occlude", o.occlude},
          {"trigger_grid", o.triggerGrid}};
}

// ------------------------------------------------------------------ does it reach a standing body? (evade timing, #36)
namespace {
bool SphereIn(uintptr_t vol, Vec loc, const int rot[3], Vec p, float r) {
  uint32_t f = Flags(vol);
  Xf base = FromRot(rot, loc);
  auto local = [](const Xf& t, Vec q) {
    Vec d = q - t.o;
    return Vec{Dot(d, t.x), Dot(d, t.y), Dot(d, t.z)};
  };
  if (f & kVolCapsule) {
    float R = GetFloat(vol, "Radius"), len = GetFloat(vol, "Length");
    Vec offLoc{};
    int offRot[3] = {0, 0, 0};
    ReadAt(vol, "m_LocationOffset", offLoc);
    game::Field fr = game::FieldOf(vol, "m_RotationOffset");
    if (fr.ok()) util::SafeRead(vol + fr.off, offRot, 12);
    Vec q = local(Then(FromRot(offRot, offLoc), base), p);
    q.x -= std::clamp(q.x, 0.0f, std::max(len, 0.0f));
    return Len(q) <= R + r;
  }
  if (f & kVolArc) {
    float R = GetFloat(vol, "Range"), h = GetFloat(vol, "Height"), w = GetFloat(vol, "BoxWidth");
    float half = std::clamp(GetFloat(vol, "Angle"), 0.5f, 360.0f) * 0.5f * kPi / 180.0f;
    Vec q = local(base, p);
    float d = std::sqrt(q.x * q.x + q.y * q.y);
    if (q.z < -r || q.z > h + r || d > R + r || q.x < -r || (w > 0 && std::fabs(q.y) > w * 0.5f + r)) return false;
    return d <= r || std::fabs(std::atan2(q.y, q.x)) <= half + std::asin(std::min(1.0f, r / d));
  }
  if (f & kVolCone) {
    float h = GetFloat(vol, "m_Height"), rf = GetFloat(vol, "m_FarRadius"), rn = GetFloat(vol, "m_NearRadius");
    Vec q = local(base, p);
    if (h <= 0 || q.x < -r || q.x > h + r) return false;
    return std::sqrt(q.y * q.y + q.z * q.z) <= rn + (rf - rn) * std::clamp(q.x / h, 0.0f, 1.0f) + r;
  }
  if (f & kVolTwoArcs)
    for (const char* which : {"One", "Two"}) {
      char fa[48], fo[48];
      snprintf(fa, sizeof fa, "m_Arc%s", which);
      snprintf(fo, sizeof fo, "m_Arc%sRotationOffset", which);
      int off[3] = {0, 0, 0};
      game::Field fr = game::FieldOf(vol, fo);
      if (fr.ok()) util::SafeRead(vol + fr.off, off, 12);
      int r2[3] = {rot[0] + off[0], rot[1] + off[1], rot[2] + off[2]};
      uintptr_t arc = GetObj(vol, fa);
      if (arc && !(Flags(arc) & kVolTwoArcs) && SphereIn(arc, loc, r2, p, r)) return true;
    }
  return false;
}
}  // namespace

bool StrikeReaches(uintptr_t proc, game::Vec feet, float radius, float height) {
  uintptr_t vol = GetObj(proc, "m_StrikeVolume");
  Vec loc{};
  int rot[3];
  game::Field fr = game::FieldOf(proc, "m_Rotation");
  if (!vol || !ReadAt(proc, "m_Location", loc) || !fr.ok() || !util::SafeRead(proc + fr.off, rot, 12)) return false;
  if (loc.x == 0 && loc.y == 0 && loc.z == 0) return false;  // not placed yet
  for (int i = 0; i <= 6; ++i) {
    float z = radius + (std::max(height, 2 * radius) - 2 * radius) * i / 6;
    if (SphereIn(vol, loc, rot, Vec{feet.x, feet.y, feet.z + z}, radius)) return true;
  }
  return false;
}

bool IsAttackVolume(uintptr_t v) { return IsAttackPain(v); }

bool VolumePlace(uintptr_t actor, float at[16]) {
  uintptr_t comp = GetObj(actor, "CollisionComponent");
  if (!comp || !(Flags(comp) & kBrushComp)) return false;
  game::Field lf = game::FieldOf(comp, "LocalToWorld");
  return lf.ok() && util::SafeRead(comp + lf.off, at, 16 * sizeof(float));
}

float VolumeDistance(uintptr_t actor, game::Vec p, const float* at) {
  float m[16];
  if (at) memcpy(m, at, sizeof m);
  else if (!VolumePlace(actor, m)) return FLT_MAX;
  uintptr_t comp = GetObj(actor, "CollisionComponent");
  if (!comp || !(Flags(comp) & kBrushComp)) return FLT_MAX;
  Xf t = FromMatrix(m);
  Vec q{p.x, p.y, p.z};
  float best = FLT_MAX;
  for (const auto& hull : ConvexOf(comp).hulls) {
    float d = -FLT_MAX;
    for (const ConvexShape::Plane& pl : hull) d = std::max(d, Dot(Norm(t.D(pl.n)), q - t.P(pl.p)));
    if (!hull.empty()) best = std::min(best, d);
  }
  return best;
}

bool WantsEvents() { return g_on[(int)Cat::Hitbox] || g_on[(int)Cat::HitMarker] || g_on[(int)Cat::Area] || g_auditOn; }

void OnEvent(uintptr_t self, uintptr_t fn, void* parms, bool after) {
  if (!WantsEvents() || !game::W().mission) return;
  if (!g_names.ok) {
    g_names.Resolve();
    if (!g_names.ok) return;
    g_auditTakeDamage = ue3::FindNameIndex("TakeDamage");
  }
  int n = ue3::ObjNameIndex(fn);
  bool hitbox = g_on[(int)Cat::Hitbox];
  if (g_on[(int)Cat::Hitbox] && (n == g_names.tick || n == g_names.preBegin || n == g_names.postBegin ||
                                  n == g_names.touch || n == g_names.destroyed) &&
      (Flags(self) & kAttackActor)) {
    if (n == g_names.destroyed) g_attackActors.erase(self);
    else g_attackActors.insert(self);
  }
  if (g_on[(int)Cat::Hitbox] && (n == g_names.onStart || n == g_names.onTick || n == g_names.cleanup) &&
      (Flags(self) & kChargeAction)) {
    if (n == g_names.cleanup) g_charges.erase(self);
    else g_charges[self] = g_clock;
  }
  if ((g_on[(int)Cat::Area] || hitbox) && (n == g_names.tick || n == g_names.destroyed || n == g_names.damageTick ||
                                            n == g_names.preBegin || n == g_names.afterDelay)) {
    uint32_t f = Flags(self);
    if (!g_on[(int)Cat::Area]) f &= kExplosion;  // Attack hitboxes alone: only Mundus' blows (CaptureArea checks)
    if (f & kEnvAttacker) {
      if (n == g_names.destroyed) g_envAttackers.erase(self);
      else g_envAttackers.insert(self);
    }
    if (f & kBallistic) {  // grenades and bombs: known from their first event on, drawn every frame while alive
      if (n == g_names.destroyed) g_ballistics.erase(self);
      else g_ballistics.insert(self);
    }
    if (f & (kExplosion | kRadialDamager)) {
      // explosions: every tick after it ran (radius grows), and at Destroyed (one-tick explosions are destroyed in
      // the frame they went off); damage zones: before each DamageTick (the hit check)
      if (n == g_names.destroyed && !after) {
        CaptureArea(self, true);
        if (auto it = g_areas.find(self); it != g_areas.end()) it->second.active = false;
      } else if (n == g_names.tick && after && (f & kExplosion)) {
        CaptureArea(self);
      } else if ((n == g_names.damageTick || n == g_names.afterDelay) && !after && (f & kRadialDamager)) {
        CaptureArea(self, true);
      }
    }
  }
  if (!after) {
    if (n == g_names.started && hitbox && (Flags(self) & kStrikeProc)) {
      Strike st;
      st.owner = GetObj(self, "m_OwningPawn");
      st.label = StrikeLabel(self);
      g_strikes[self] = st;
    } else if (n == g_names.stopped && (Flags(self) & kStrikeProc)) {
      CaptureStrike(self, true);  // the last position, if no frame captured it yet
      g_strikes.erase(self);
    } else if (parms) {
      bool markers = g_on[(int)Cat::HitMarker];
      // where the strike volume met the victim's body: NTCombat_IntersectInfo.IntersectionPoint (+0xC, valid +0x18)
      if (n == g_names.contacted) {
        ue3::TArrayRaw a = *reinterpret_cast<const ue3::TArrayRaw*>(parms);
        uintptr_t proc = *reinterpret_cast<const uintptr_t*>((const uint8_t*)parms + 0x10);
        uintptr_t owner = ue3::IsObject(proc) ? GetObj(proc, "m_OwningPawn") : 0;
        g_lastVolumeHit = {g_clock, owner};
        for (int i = 0; markers && i < a.num && i < 32 && a.data; ++i) {
          uint32_t valid = util::ReadOr<uint32_t>(a.data + i * 0x28 + 0x18);
          Vec p{};
          if ((valid & 1) && util::Read(a.data + i * 0x28 + 0xC, p)) AddMarker(p, IsDante(owner));
        }
      } else if (n == g_names.strikeCb && (Flags(self) & kProjectile)) {
        uintptr_t owner = GetObj(self, "m_OwningPawn");
        g_lastVolumeHit = {g_clock, owner};
        uint32_t valid = *reinterpret_cast<const uint32_t*>((const uint8_t*)parms + 0x18);
        if (markers && (valid & 1)) AddMarker(*reinterpret_cast<const Vec*>((const uint8_t*)parms + 0xC), IsDante(owner));
      } else if (n == g_names.contact) {
        uintptr_t contact = *reinterpret_cast<const uintptr_t*>(parms);
        if (ue3::IsObject(contact)) {
          // a hit from an explosion / damage zone: its shape now (one-tick explosions have no tick before this)
          uintptr_t minion = GetObj(contact, "OriginatorMinion");
          if (g_testSrc && IsDante(GetObj(self, "Owner")) &&
              (minion == g_testSrc ||
               game::GetStr(contact, "DefinitionPathName").find(g_testName + ":") != std::string::npos)) {  // Dev: area test
            ++g_testHits;
            g_testDmg += GetFloat(contact, "DamageAmount");
            Vec d{}, a{};  // where Dante stood at this hit (he may be pushed around by earlier hits)
            if (ActorLoc(GetObj(self, "Owner"), d) && ActorLoc(g_testSrc, a)) {
              float h = Len(Vec{d.x - a.x, d.y - a.y, 0});
              g_testMin = std::min(g_testMin, h), g_testMax = std::max(g_testMax, h);
            }
          }
          if (minion && (g_on[(int)Cat::Area] || hitbox) && (Flags(minion) & (kExplosion | kRadialDamager))) CaptureArea(minion, true);
          if (g_auditOn) {
            uintptr_t attacker = GetObj(contact, "OriginatorActor");
            AuditHit(self, contact, !(g_lastVolumeHit.t == g_clock && g_lastVolumeHit.owner == attacker));
          }
          OnContact(self, contact, markers, hitbox);
        }
      } else if (g_auditOn && n == g_auditTakeDamage) {
        AuditTakeDamage(self);
      }
    }
  } else if (hitbox) {
    if (n == g_names.processTick) {
      if (g_strikes.count(self)) CaptureStrike(self, false);
    } else if (n == g_names.tick && (Flags(self) & kProjectile)) {
      CaptureProjectile(self);
    }
  }
}

void OnFrame(const game::World& w) {
  if (!AnyOn() || !w.mission) {
    if (g_gen != ~0u) {
      ClearWorld();
      g_gen = ~0u;
      Publish(std::make_shared<Frame>(), Stats{});
    }
    return;
  }
  LARGE_INTEGER q0, q1, qf;
  QueryPerformanceCounter(&q0);
  if (w.gen != g_gen) {  // another map, checkpoint or restart: everything game-side is new
    ClearWorld();
    g_gen = w.gen;
  }
  g_clock += w.gameDt;
  auto f = std::make_shared<Frame>();
  Stats st;
  if (!game::CameraPov(w, f->cam)) {
    Publish(f, st);
    return;
  }
  Options opt = Opt();
  float maxDist = opt.maxDistance * 100.0f;  // metres -> game units
  f->valid = true;
  f->at = GetTickCount64();

  // characters
  auto character = [&](uintptr_t pawn, Cat c, bool capsule) {
    Vec loc{};
    if (!pawn || !ActorLoc(pawn, loc) || !InRange(f->cam, loc, maxDist, 300)) return;
    st.bodies += DrawCharacter(Sink{&f->lines, Color(c)}, pawn, capsule);
  };
  if (g_on[(int)Cat::Enemy])
    for (uintptr_t e : enemies::ActiveEnemies(w)) character(e, Cat::Enemy, g_moveCapsule[0]);
  if (g_on[(int)Cat::Player]) character(w.pawn, Cat::Player, g_moveCapsule[1]);

  // attack hitboxes: shapes captured at every check of running strikes, kept a little and faded
  float linger = g_linger;
  for (auto it = g_strikes.begin(); it != g_strikes.end();)
    it = game::Alive(it->first) ? std::next(it) : g_strikes.erase(it);
  for (auto it = g_projectiles.begin(); it != g_projectiles.end();)
    it = game::Alive(it->first) && g_clock - it->second < 0.5 ? std::next(it) : g_projectiles.erase(it);
  for (auto it = g_areas.begin(); it != g_areas.end();)
    it = game::Alive(it->first) && g_clock - it->second.lastCapture < 5.0 ? std::next(it) : g_areas.erase(it);
  if (!g_on[(int)Cat::Area] && !g_on[(int)Cat::Hitbox]) g_areas.clear();
  if (!g_on[(int)Cat::Hitbox] || !g_on[(int)Cat::Area]) {
    bool keepHit = g_on[(int)Cat::Hitbox], keepArea = g_on[(int)Cat::Area];
    g_ghosts.erase(std::remove_if(g_ghosts.begin(), g_ghosts.end(),
                                  [&](const Ghost& g) { return !(g.area && keepArea) && !((!g.area || g.strike) && keepHit); }),
                   g_ghosts.end());
  }
  if (g_on[(int)Cat::Hitbox]) {
    // charges: while the pawn runs at Dante, its movement capsule is the hitbox (DVAction_ChargeableEnemy_Attack:
    // Touch / CollisionNotify of the pawn itself)
    for (auto it = g_charges.begin(); it != g_charges.end();) {
      uintptr_t act = it->first;
      if (!game::Alive(act) || g_clock - it->second > 0.5) {
        it = g_charges.erase(it);
        continue;
      }
      ++it;
      uintptr_t pawn = GetObj(act, "m_OwningPawn");
      if (!pawn || !GetBool(act, "m_bStartedCharge")) continue;
      double& last = g_projectiles[act];
      if (last > 0 && g_clock - last < 1.0 / 60.0) continue;
      last = g_clock;
      game::Field wc = game::FieldOf(pawn, "worldCollision");
      Vec loc{}, off{};
      float hr[2];
      if (!wc.ok() || !ActorLoc(pawn, loc) || !util::Read(pawn + wc.off + 4, off) ||
          !util::SafeRead(pawn + wc.off + 0x10, hr, 8) || hr[0] <= 1 || hr[1] <= 1 || hr[0] > 5000)
        continue;
      Ghost g;
      g.key = act;
      g.t = g_clock;
      g.col = IsDante(pawn) ? Color(Cat::Hitbox) : EnemyHitboxColor();
      Cylinder(Sink{&g.lines, g.col}, loc + off + Vec{0, 0, hr[0]}, hr[1], hr[0]);
      g.label = "Charge (body hits)";
      g.labelAt = loc + off + Vec{0, 0, hr[0] * 2};
      g_ghosts.push_back(std::move(g));
    }
    for (auto it = g_attackActors.begin(); it != g_attackActors.end();) {
      uintptr_t a = *it;
      if (!game::Alive(a) || GetBool(a, "bDeleteMe")) {
        it = g_attackActors.erase(it);
        continue;
      }
      ++it;
      Vec loc{};
      if (ActorLoc(a, loc) && InRange(f->cam, loc, maxDist, 500)) CaptureAttackActor(a, f->cam);
    }
  } else {
    g_attackActors.clear();
    g_charges.clear();
  }
  float areaLinger = g_areaLinger;
  if (g_on[(int)Cat::Area]) {
    CaptureDtWave(w.pawn);
    for (auto it = g_envAttackers.begin(); it != g_envAttackers.end();) {
      if (!game::Alive(*it) || GetBool(*it, "bDeleteMe")) {
        it = g_envAttackers.erase(it);
        continue;
      }
      CaptureArea(*it);
      ++it;
    }
    for (uintptr_t e : enemies::ActiveEnemies(w)) CaptureDtWave(e);
    for (auto it = g_ballistics.begin(); it != g_ballistics.end();) {
      uintptr_t b = *it;
      if (!game::Alive(b) || GetBool(b, "bDeleteMe")) {
        it = g_ballistics.erase(it);
        continue;
      }
      ++it;
      Vec loc{};
      if (!ActorLoc(b, loc) || !InRange(f->cam, loc, maxDist, 500)) continue;
      Vec top{};
      uintptr_t owner = GetObj(b, "m_OwningPawn");
      BallisticLines(Sink{&f->lines, Color(Cat::Area)}, b, top);
      if (opt.labels) f->labels.push_back({top, Color(Cat::Area), IsDante(owner) ? "Bomb" : "Grenade"});
      ++st.areas;
    }
  } else {
    g_ballistics.clear();
    g_envAttackers.clear();
  }
  std::unordered_map<uintptr_t, double> newest;
  for (const Ghost& g : g_ghosts) newest[g.key] = std::max(newest[g.key], g.t);
  std::deque<Ghost> keep;
  for (Ghost& g : g_ghosts) {
    bool active = g_strikes.count(g.key) || g_projectiles.count(g.key);
    double age = g_clock - g.t;
    if (g.area) {
      auto a = g_areas.find(g.key);
      active = a != g_areas.end() && a->second.active && age <= a->second.hold;
    }
    bool latest = newest[g.key] == g.t;
    if (g.area && !latest) continue;  // a growing explosion: only its current size (no trail of older spheres)
    float life = std::max(g.area && !g.strike ? areaLinger : linger, g.minLife);
    float alpha;
    if (active && latest) alpha = 1.0f;  // still checking hits
    else if (life > 0 && age <= life) alpha = 0.85f * (1.0f - (float)(age / life)) + 0.1f;
    else continue;
    if (InRange(f->cam, g.labelAt, maxDist, 500)) {
      for (const Line& l : g.lines) f->lines.push_back({l.a, l.b, WithAlpha(l.col, alpha)});
      if (opt.labels && latest && !g.label.empty()) f->labels.push_back({g.labelAt, WithAlpha(g.col, alpha), g.label});
      if (latest) ++(g.area ? st.areas : st.strikes);
    }
    keep.push_back(std::move(g));
  }
  g_ghosts.swap(keep);

  // hit markers: a small star where the hit was counted, for a second
  if (!g_on[(int)Cat::HitMarker]) g_markers.clear();
  while (!g_markers.empty() && g_clock - g_markers.front().t > 1.0) g_markers.pop_front();
  for (const Marker& m : g_markers) {
    if (!InRange(f->cam, m.p, maxDist)) continue;
    float a = 1.0f - (float)((g_clock - m.t) / 1.0);
    Sink s{&f->lines, WithAlpha(m.dante ? Color(Cat::HitMarker) : HitOnDanteColor(), a)};
    const float r = 7;
    s.L(m.p - Vec{r, 0, 0}, m.p + Vec{r, 0, 0});
    s.L(m.p - Vec{0, r, 0}, m.p + Vec{0, r, 0});
    s.L(m.p - Vec{0, 0, r}, m.p + Vec{0, 0, r});
    Xf id;
    Sphere(s, id, m.p, 4);
    ++st.markers;
  }

  // triggers and invisible walls (one scan finds both; a level that stops being visible hides them at once)
  bool trig = g_on[(int)Cat::Cutscene] || g_on[(int)Cat::Arena] || g_on[(int)Cat::OtherTrigger] || g_on[(int)Cat::Loading];
  bool walls = g_on[(int)Cat::Walls], hazards = g_on[(int)Cat::Hazard];
  std::unordered_set<uintptr_t> levels;
  g_shapeNow.clear();
  bool hits = g_on[(int)Cat::Hitbox];
  if (trig || walls || hazards || hits) {
    ScanTick(w);
    levels = VisibleLevels(w);
  }
  if (walls) {
    uintptr_t dante = w.pawn ? ue3::ObjClass(w.pawn) : 0;
    Sink s{&f->lines, Color(Cat::Walls), opt.occlude};
    for (uintptr_t a : g_walls) {
      if (!game::Alive(a) || !levels.count(ue3::ObjOuter(a)) || GetBool(a, "bDeleteMe")) continue;
      // only what stops Dante now: collision on (dynamic walls are switched by the level script) and, for walls
      // meant for some classes only, Dante's class among them
      if (!GetBool(a, "bCollideActors") || !GetBool(a, "bBlockActors")) continue;
      ue3::TArrayRaw only{};
      if (dante && ReadArr(a, "m_aBlockedClassList", only) && only.num > 0) {
        bool blocks = false;
        for (int i = 0; i < only.num && i < 32 && !blocks; ++i) {
          uintptr_t cls = util::ReadOr<uintptr_t>(only.data + i * 4);
          blocks = cls && ue3::IsObject(cls) && ue3::IsChildOf(dante, ue3::ObjName(cls).c_str());
        }
        if (!blocks) continue;
      }
      ++st.walls;
      Vec top{};
      DrawVolume(s, a, f->cam, maxDist, top, true, g_wallGrid);
    }
  }
  // NTPainVolume.CanDamage: ExcludeClasses first, then IncludeClasses, else bAllClassesIncluded.
  auto hurtsDante = [&](uintptr_t vol) {
    uintptr_t dc = w.pawn ? ue3::ObjClass(w.pawn) : 0;
    if (!dc) return true;
    auto inList = [&](const char* field) {
      ue3::TArrayRaw l{};
      if (!ReadArr(vol, field, l)) return -1;
      for (int i = 0; i < l.num && i < 32; ++i) {
        uintptr_t c = util::ReadOr<uintptr_t>(l.data + i * 4);
        if (c && ue3::IsObject(c) && ue3::IsChildOf(dc, ue3::ObjName(c).c_str())) return 1;
      }
      return l.num > 0 ? 0 : -1;  // -1: empty list
    };
    if (inList("ExcludeClasses") == 1) return false;
    int inc = inList("IncludeClasses");
    if (inc == 1) return true;
    return GetBool(vol, "bAllClassesIncluded");
  };
  // Boss attacks made in the level script: a pain volume riding on a moving object (Mundus' goop arm, #36). The game
  // marks the ones that are attacks itself: Dante's last-second-evade double is in their class list.
  if (hits)
    for (uintptr_t a : g_pains) {
      if (!game::Alive(a) || GetBool(a, "bDeleteMe") || !IsAttackPain(a)) continue;
      if (!GetBool(a, "bEnabled") || !GetBool(a, "bCollideActors")) continue;
      Ghost g;
      g.key = a;
      g.t = g_clock;
      g.col = EnemyHitboxColor();
      double& last = g_projectiles[a];
      if (last > 0 && g_clock - last < 1.0 / 60.0) continue;
      last = g_clock;
      Vec top{};
      if (!DrawVolume(Sink{&g.lines, g.col}, a, f->cam, FLT_MAX, top, false, false, false, true)) continue;
      g_shapeNow.insert(a);
      g.label = "Moving attack (hurts on touch)";
      g.labelAt = top;
      // it moves: only its last place stays on screen, no trail
      g_ghosts.erase(std::remove_if(g_ghosts.begin(), g_ghosts.end(), [&](const Ghost& o) { return o.key == a; }), g_ghosts.end());
      g_ghosts.push_back(std::move(g));
      if (g_ghosts.size() > 800) g_ghosts.pop_front();
    }
  if (hazards) {
    // Level hazards: pain volumes (NTPainVolume / DVPainVolume) - fire, spikes, poison of the level. They hurt what
    // touches the volume (entry damage, then every m_fDamageInterval s); faint with "(off)" while switched off.
    for (uintptr_t a : g_pains) {
      if (!game::Alive(a) || !levels.count(ue3::ObjOuter(a)) || GetBool(a, "bDeleteMe")) continue;
      bool on = GetBool(a, "bEnabled") && GetBool(a, "bCollideActors");
      bool dante = hurtsDante(a);  // some are kill zones for enemies only (pits Dante can knock them into)
      uint32_t col = WithAlpha(Color(Cat::Hazard), on && dante ? 1.0f : 0.3f);
      uint32_t group = (uint32_t)a;
      Vec top{};
      if (!DrawVolume(Sink{&f->lines, col, opt.occlude, group}, a, f->cam, maxDist, top, false, false)) continue;
      ++st.hazards;
      if (on) g_shapeNow.insert(a);
      if (opt.labels) {
        char b[64];
        float iv = GetFloat(a, "m_fDamageInterval");
        if (GetBool(a, "bDamageOverTime") && iv > 0) snprintf(b, sizeof b, "Hazard: hurts every %.1f s", iv);
        else snprintf(b, sizeof b, "Hazard: hurts on touch");
        f->labels.push_back({top, col, !on ? std::string(b) + " (off)" : !dante ? "Hazard: enemies only" : std::string(b), group});
      }
    }
  }
  if (trig) {
    bool cinematic = GetBool(w.pc, "bCinematicMode");
    int enemyCount = -1;
    for (const Trigger& t : g_triggers) {
      Cat c = t.kind == TKind::Arena      ? Cat::Arena
              : t.kind == TKind::Cutscene ? Cat::Cutscene
              : t.kind == TKind::Loading  ? Cat::Loading
                                          : Cat::OtherTrigger;
      ++st.triggers[t.kind == TKind::Cutscene ? 0 : t.kind == TKind::Arena ? 1 : t.kind == TKind::Loading ? 3 : 2];
      if (!game::Alive(t.ev) || !game::Alive(t.orig) || !levels.count(ue3::ObjOuter(t.orig))) continue;
      int count = GetInt(t.ev, "TriggerCount");
      auto known = g_trigCount.find(t.ev);
      if (known != g_trigCount.end() && count > known->second) {
        if (enemyCount < 0) enemyCount = (int)enemies::ActiveEnemies(w).size();
        LOG("visuals: trigger fired: %s (%s, %s) - enemies %d, cutscene %d", t.label.c_str(), ue3::ObjName(t.ev).c_str(),
            t.path.c_str(), enemyCount, cinematic);
        g_fired.push_back({t.label, GetTickCount64(), enemyCount, cinematic});
      }
      g_trigCount[t.ev] = count;
      if (!g_on[(int)c]) continue;
      // switched off by the level script for now, or fired as often as it may: drawn faint
      int maxCount = GetInt(t.ev, "MaxTriggerCount");
      bool off = !GetBool(t.ev, "bEnabled"), used = maxCount > 0 && count >= maxCount;
      uint32_t col = WithAlpha(Color(c), off || used ? 0.3f : 1.0f);
      Vec top{};
      // triggers are few and matter far away too (where the next fight starts): no distance limit
      uint32_t group = (uint32_t)t.orig;
      if (DrawVolume(Sink{&f->lines, col, opt.occlude, group}, t.orig, f->cam, FLT_MAX, top, false, opt.triggerGrid, true) &&
          opt.labels)
        f->labels.push_back({top, col, used ? t.label + " (used)" : off ? t.label + " (off)" : t.label, group});
    }
    // LevelStreamingVolumes (loading zones without a script): faint while switched off (bDisabled)
    Vec dl{};
    bool danteOk = w.pawn && ActorLoc(w.pawn, dl);
    for (const StreamVol& v : g_streamVols) {
      if (!game::Alive(v.vol) || !levels.count(ue3::ObjOuter(v.vol))) continue;
      ++st.triggers[3];
      bool off = GetBool(v.vol, "bDisabled");
      // log: Dante entering / leaving it (bounds first, then the engine's own point test)
      bool inside = false;
      if (danteOk) {
        uintptr_t comp = GetObj(v.vol, "CollisionComponent");
        struct {
          Vec o, e;
          float r;
        } b{};
        if (comp && ReadAt(comp, "Bounds", b) && std::fabs(dl.x - b.o.x) <= b.e.x && std::fabs(dl.y - b.o.y) <= b.e.y &&
            std::fabs(dl.z - b.o.z) <= b.e.z) {
          engine::Call cp(v.vol, "EncompassesPoint");
          if (cp.Valid()) {
            cp.Raw(cp.ParamName(0).c_str(), &dl, 12);
            inside = cp.Invoke() && cp.RetData() && *reinterpret_cast<const uint32_t*>(cp.RetData()) != 0;
          } else {
            inside = true;
          }
        }
      }
      uint8_t& was = g_inVol[v.vol];
      if (inside != (was != 0)) LOG("visuals: Dante %s loading zone %s (%s%s)", inside ? "entered" : "left", v.label.c_str(),
                                    ue3::ObjName(v.vol).c_str(), off ? ", off" : "");
      was = inside;
      if (!g_on[(int)Cat::Loading]) continue;
      uint32_t col = WithAlpha(Color(Cat::Loading), off ? 0.3f : 1.0f);
      uint32_t group = (uint32_t)v.vol;
      Vec top{};
      if (DrawVolume(Sink{&f->lines, col, opt.occlude, group}, v.vol, f->cam, FLT_MAX, top, false, opt.triggerGrid, true) &&
          opt.labels)
        f->labels.push_back({top, col, off ? v.label + " (off)" : v.label, group});
    }
    // log: every streaming level that starts / stops being loaded or visible (to check the loading zones)
    {
      ue3::TArrayRaw a{};
      if (ReadArr(w.world, "StreamingLevels", a))
        for (int i = 0; i < a.num && i < 512; ++i) {
          uintptr_t ls = util::ReadOr<uintptr_t>(a.data + i * 4);
          if (!ue3::IsObject(ls)) continue;
          uint8_t now = (GetObj(ls, "LoadedLevel") ? 1 : 0) | (GetBool(ls, "bIsVisible") ? 2 : 0);
          auto it = g_levelState.find(ls);
          if (it != g_levelState.end() && it->second != now)
            LOG("visuals: level streaming: %s %s%s (Dante at %.0f %.0f %.0f)", game::GetName(ls, "PackageName").c_str(),
                (now & 1) != (it->second & 1) ? ((now & 1) ? "loaded" : "unloaded") : "",
                (now & 2) != (it->second & 2) ? ((now & 2) ? " shown" : " hidden") : "", dl.x, dl.y, dl.z);
          g_levelState[ls] = now;
        }
    }
    for (auto it = g_fired.begin(); it != g_fired.end();) {
      if (GetTickCount64() - it->at < 5000) {
        ++it;
        continue;
      }
      LOG("visuals: 5 s after '%s': enemies %d -> %d, cutscene %d -> %d", it->what.c_str(), it->enemies,
          (int)enemies::ActiveEnemies(w).size(), it->cinematic, cinematic);
      it = g_fired.erase(it);
    }
  } else if (!walls && !g_triggers.empty()) {  // the wall scan keeps the list: no rebuild every scan
    g_triggers.clear();
    g_streamVols.clear();
  }
  if (!trig && !walls && !hazards && !hits && (g_scan.running || g_nextScan)) {
    g_scan = Scan{};
    g_nextScan = 0;
    g_walls.clear();
    g_pains.clear();
    g_streamVols.clear();
  }

  QueryPerformanceCounter(&q1);
  QueryPerformanceFrequency(&qf);
  st.collectMs = (float)((q1.QuadPart - q0.QuadPart) * 1000.0 / qf.QuadPart);
  st.lines = (int)f->lines.size();
  st.labels = (int)f->labels.size();
  Publish(std::move(f), st);
}

// Render thread. Camera of the frame the shapes were collected in; segments are clipped against the near
// plane before projecting, so nothing behind the camera turns into a line across the screen.
void Draw() {
  g_occ.lines.clear();
  g_occ.planeOn = false;
  std::shared_ptr<const Frame> f;
  {
    std::lock_guard<std::mutex> lk(g_frameMu);
    f = g_frame;
  }
  if (!f || !f->valid || (f->lines.empty() && f->labels.empty())) return;
  if (GetTickCount64() - f->at > 300) return;  // loading screen / pause of the game thread: no stale shapes
  g_lastCam = f->cam;
  g_lastCamOk = true;
  LARGE_INTEGER q0, q1, qf;
  QueryPerformanceCounter(&q0);
  ImVec2 ds = ImGui::GetIO().DisplaySize;
  Xf cam = FromRot(f->cam.rot, f->cam.loc);
  float fov = (f->cam.fov > 5 && f->cam.fov < 170 ? f->cam.fov : 90.0f) * kPi / 180.0f;
  float cx = ds.x * 0.5f, cy = ds.y * 0.5f, focal = cx / std::tan(fov * 0.5f);
  const float nearZ = 5.0f;
  auto toView = [&](Vec p) {
    Vec d = p - cam.o;
    return Vec{Dot(d, cam.x), Dot(d, cam.y), Dot(d, cam.z)};  // depth, right, up
  };
  auto toScreen = [&](Vec v) { return ImVec2(cx + v.y * focal / v.x, cy - v.z * focal / v.x); };
  Options opt = Opt();
  float th = opt.thickness * std::max(1.0f, ds.y / 1080.0f);
  ImDrawList* dl = ImGui::GetBackgroundDrawList();  // under the menu and the damage log
  float margin = std::max(ds.x, ds.y) * 2.0f;
  // Lines hidden behind walls go to the D3D9 hook's layer in world space, pulled 8 units toward the camera so lines
  // lying on a floor or in a wall are not lost to depth rounding.
  bool occ = g_occLive;
  g_occ.thickness = opt.thickness;
  g_occ.cam[0] = f->cam.loc.x, g_occ.cam[1] = f->cam.loc.y, g_occ.cam[2] = f->cam.loc.z;
  auto pulled = [&](Vec p, float* out) {
    Vec d = f->cam.loc - p;
    float len = Len(d);
    if (len > 1) p = p + d * (std::min(8.0f, len * 0.5f) / len);
    out[0] = p.x, out[1] = p.y, out[2] = p.z;
  };
  bool all = g_occludeAll;
  for (const Line& l : f->lines) {
    if ((l.occlude || all) && occ) {
      OccLine o;
      pulled(l.a, o.a);
      pulled(l.b, o.b);
      uint32_t c = l.col;  // ImGui ABGR -> D3D ARGB
      o.argb = (c & 0xFF00FF00u) | ((c & 0xFFu) << 16) | ((c >> 16) & 0xFFu);
      o.group = l.group;
      g_occ.lines.push_back(o);
      continue;
    }
    Vec a = toView(l.a), b = toView(l.b);
    if (a.x < nearZ && b.x < nearZ) continue;
    if (a.x < nearZ) a = a + (b - a) * ((nearZ - a.x) / (b.x - a.x));
    else if (b.x < nearZ) b = b + (a - b) * ((nearZ - b.x) / (a.x - b.x));
    ImVec2 pa = toScreen(a), pb = toScreen(b);
    if ((pa.x < 0 && pb.x < 0) || (pa.x > ds.x && pb.x > ds.x) || (pa.y < 0 && pb.y < 0) || (pa.y > ds.y && pb.y > ds.y)) continue;
    if (std::fabs(pa.x) > margin || std::fabs(pa.y) > margin || std::fabs(pb.x) > margin || std::fabs(pb.y) > margin) {
      // very long after projection (an endpoint just in front of the camera): cut to the screen neighbourhood
      ImVec2 d(pb.x - pa.x, pb.y - pa.y);
      float t0 = 0, t1 = 1;
      auto clip = [&](float p, float q) {  // Liang-Barsky
        if (std::fabs(p) < 1e-6f) return q >= 0;
        float r = q / p;
        if (p < 0) { if (r > t1) return false; if (r > t0) t0 = r; }
        else { if (r < t0) return false; if (r < t1) t1 = r; }
        return true;
      };
      if (!(clip(-d.x, pa.x + margin) && clip(d.x, ds.x + margin - pa.x) && clip(-d.y, pa.y + margin) && clip(d.y, ds.y + margin - pa.y)))
        continue;
      pb = ImVec2(pa.x + d.x * t1, pa.y + d.y * t1);
      pa = ImVec2(pa.x + d.x * t0, pa.y + d.y * t0);
    }
    dl->AddLine(pa, pb, l.col, th);
  }
  if (g_testPlane > 0 && occ) {
    // Dev: what the depth test hides at this distance - the plane covers only what is farther than it
    Xf c = FromRot(f->cam.rot, f->cam.loc);
    Vec p = f->cam.loc + c.x * (g_testPlane * 100.0f);
    g_occ.planeOn = true;
    g_occ.plane[0] = p.x, g_occ.plane[1] = p.y, g_occ.plane[2] = p.z;
  }
  if (!occ) g_groupVisible.clear();
  int labelsHidden = 0;
  if (!f->labels.empty()) {
    ImFont* font = ui::Get(ui::F::Mono, ImGui::GetFontSize() * 0.95f);
    float px = font->FontSize;  // the size it was built for: sharp
    for (const Label& l : f->labels) {
      if (occ && l.group) {  // a trigger hidden behind walls: no label either (not known yet: shown)
        auto it = g_groupVisible.find(l.group);
        if (it != g_groupVisible.end() && !it->second) {
          ++labelsHidden;
          continue;
        }
      }
      Vec v = toView(l.p);
      if (v.x < nearZ) continue;
      ImVec2 s = toScreen(v);
      if (s.x < -200 || s.x > ds.x + 200 || s.y < -50 || s.y > ds.y + 50) continue;
      ImVec2 ts = font->CalcTextSizeA(px, FLT_MAX, 0, l.text.c_str());
      ImVec2 pos(std::floor(s.x - ts.x * 0.5f), std::floor(s.y - ts.y - 2));
      uint32_t shadow = WithAlpha(IM_COL32(0, 0, 0, 255), ((l.col >> IM_COL32_A_SHIFT) & 0xFF) / 255.0f * 0.85f);
      dl->AddText(font, px, ImVec2(pos.x + 1, pos.y + 1), shadow, l.text.c_str());
      dl->AddText(font, px, pos, l.col, l.text.c_str());
    }
  }
  QueryPerformanceCounter(&q1);
  QueryPerformanceFrequency(&qf);
  std::lock_guard<std::mutex> lk(g_statMu);
  g_stats.drawMs = (float)((q1.QuadPart - q0.QuadPart) * 1000.0 / qf.QuadPart);
  g_stats.labelsHidden = labelsHidden;
}

// Dev / autorun: spawns the game's own explosion (NTExplosionParameters) or damage zone (DVRadialDamagerParameters)
// named paramsName at Dante's feet + (dx, 0, dz) and sets it off; AreaTestResult() then tells how often it hit him.
std::string AreaTest(const std::string& paramsName, float dx, float dz) {
  uintptr_t dante = game::W().pawn;
  if (!dante) return "no Dante";
  uintptr_t par = 0;
  for (const char* cls : {"NTExplosionParameters", "DVExplosionParameters", "DVRadialDamagerParameters"})
    if (!par) par = ue3::FindObject(cls, paramsName.c_str());
  if (!par) return "parameters not found: " + paramsName;
  bool radial = ue3::IsChildOf(ue3::ObjClass(par), "DVRadialDamagerParameters");
  uintptr_t cls = GetObj(par, radial ? "DamagerClass" : "ExplosionClass");
  Vec loc{};
  int rot[3] = {0, 0, 0};
  game::Field fr = game::FieldOf(dante, "Rotation");
  if (!cls || !ActorLoc(dante, loc) || !fr.ok() || !util::SafeRead(dante + fr.off, rot, 12)) return "no class / location";
  int yaw[3] = {0, rot[1], 0};
  loc = loc + FromRot(yaw).x * dx + Vec{0, 0, dz};  // dx ahead of Dante (in view of the camera behind him)
  engine::Call sp(dante, "Spawn");
  if (!sp.Valid()) return "no Spawn";
  sp.Obj("SpawnClass", cls).Raw("SpawnLocation", &loc, 12).Bool("bNoCollisionFail", true);
  if (!sp.Invoke() || !sp.RetData()) return "spawn failed: " + sp.Error();
  uintptr_t a = *reinterpret_cast<const uintptr_t*>(sp.RetData());
  if (!ue3::IsObject(a)) return "spawn returned nothing";
  g_testSrc = a;
  g_testName = paramsName;
  g_testHits = 0;
  g_testDmg = 0;
  g_testMin = 1e9f, g_testMax = 0;
  engine::Call in(a, "Initialise");
  in.Raw(in.ParamName(0).c_str(), &par, 4);
  if (!in.Invoke()) return "Initialise failed: " + in.Error();
  engine::Call go(a, radial ? "StartDamage" : "Explode");
  if (!go.Invoke()) return "start failed: " + go.Error();
  char b[320];
  Vec dl{};
  ActorLoc(dante, dl);
  Vec ea{};
  ActorLoc(a, ea);
  snprintf(b, sizeof b, "%s %s at dx %.0f dz %.0f (reach %.0f; Dante's feet %.0f away, %.0f below)", ue3::ClassNameOf(a).c_str(),
           paramsName.c_str(), dx, dz,
           radial ? [&] { float r = 0; ReadAt(par, "CombatDamageData", r); return r; }() : ExplosionReach(par),
           Len(Vec{ea.x - dl.x, ea.y - dl.y, 0}), ea.z - dl.z);
  return b;
}
std::string AreaTestResult() {
  char b[160];
  snprintf(b, sizeof b, "hits on Dante %d, damage %.0f, Dante's feet %.0f..%.0f from it at the hits", g_testHits, g_testDmg,
           g_testHits ? g_testMin : 0.0f, g_testMax);
  return b;
}

Stats GetStats() {
  std::lock_guard<std::mutex> lk(g_statMu);
  return g_stats;
}

std::vector<std::string> DebugLines(const std::string& what) {
  std::vector<std::string> out;
  if (what.rfind("audit", 0) == 0) {  // audit 1 | 0 | clear | (nothing: the table)
    std::string a = what.size() > 6 ? what.substr(6) : "";
    if (a == "1" || a == "0") g_auditOn = a == "1";
    if (a == "clear" || a == "1") g_audit.clear();
    int hits = 0, shape = 0, line = 0;
    int other = 0;  // not damage (Kill all, parry checks) - not counted
    for (auto& [k, r] : g_audit) {
      if (k.rfind("tool/", 0) == 0 || k.rfind("no damage", 0) == 0) {
        other += r.hits;
        continue;
      }
      hits += r.hits, shape += r.shape, line += r.line;
    }
    char b[256];
    snprintf(b, sizeof b, "audit %s: %d hits, %d with a shape, %d with a line only, %d without anything (%zu sources; "
             "%d contacts without damage not counted)", g_auditOn ? "on" : "off", hits, shape, line, hits - shape - line,
             g_audit.size(), other);
    out.push_back(b);
    if (a == "full")
      for (auto& [k, r] : g_audit) {
        snprintf(b, sizeof b, "audit row: hits %d shape %d line %d none %d | ", r.hits, r.shape, r.line, r.hits - r.shape - r.line);
        out.push_back(b + k + " | def " + r.example);
      }
    return out;
  }
  if (what.rfind("probe", 0) == 0) {
    g_probe = what.size() > 6 ? atoi(what.c_str() + 6) : 10;
    g_probed.clear();
    out.push_back("probing the next " + std::to_string(g_probe) + " strike shapes");
    return out;
  }
  Stats st = GetStats();
  char b[512];
  snprintf(b, sizeof b,
           "lines %d labels %d (hidden behind walls %d) bodies %d strikes %d areas %d hazards %d markers %d triggers c%d a%d o%d l%d walls %d "
           "collect %.2f ms draw %.2f ms hiding %s",
           st.lines, st.labels, st.labelsHidden, st.bodies, st.strikes, st.areas, st.hazards, st.markers, st.triggers[0], st.triggers[1],
           st.triggers[2], st.triggers[3], st.walls, st.collectMs, st.drawMs, g_occLive ? "works" : "not available");
  out.push_back(b);
  if (what == "reach") {  // what the "other" triggers lead to: script node classes, by number of triggers
    std::map<std::string, int> hist;
    int n = 0;
    for (const Trigger& t : g_triggers) {
      if (t.kind != TKind::Other || !game::Alive(t.ev)) continue;
      ++n;
      std::vector<std::string> v;
      std::string path;
      Classify(t.ev, path, &v);
      std::sort(v.begin(), v.end());
      v.erase(std::unique(v.begin(), v.end()), v.end());
      for (const std::string& c : v) ++hist[c];
    }
    std::vector<std::pair<int, std::string>> top;
    for (auto& [c, k] : hist) top.push_back({k, c});
    std::sort(top.rbegin(), top.rend());
    std::string line = "reach of " + std::to_string(n) + " other triggers:";
    for (size_t i = 0; i < top.size() && i < 40; ++i) line += " " + top[i].second + "=" + std::to_string(top[i].first);
    out.push_back(line);
  }
  if (what == "hazards")
    for (uintptr_t a : g_pains) {
      Vec loc{};
      ActorLoc(a, loc);
      snprintf(b, sizeof b, "hazard %s %s at (%.0f %.0f %.0f) enabled %d collide %d over_time %d interval %.2f", ue3::ClassNameOf(a).c_str(),
               ue3::ObjName(a).c_str(), loc.x, loc.y, loc.z, GetBool(a, "bEnabled"), GetBool(a, "bCollideActors"),
               GetBool(a, "bDamageOverTime"), GetFloat(a, "m_fDamageInterval"));
      out.push_back(b);
    }
  if (what == "walls")
    for (uintptr_t a : g_walls) {
      Vec loc{};
      ActorLoc(a, loc);
      ue3::TArrayRaw only{};
      ReadArr(a, "m_aBlockedClassList", only);
      std::string cls;
      for (int i = 0; i < only.num && i < 8; ++i) cls += " " + ue3::ObjName(util::ReadOr<uintptr_t>(only.data + i * 4));
      snprintf(b, sizeof b, "wall %s %s at (%.0f %.0f %.0f) collide %d block %d only:%s", ue3::ClassNameOf(a).c_str(),
               ue3::ObjName(a).c_str(), loc.x, loc.y, loc.z, GetBool(a, "bCollideActors"), GetBool(a, "bBlockActors"),
               cls.c_str());
      out.push_back(b);
    }
  if (what == "triggers")
    for (const StreamVol& v : g_streamVols) {
      Vec loc{};
      ActorLoc(v.vol, loc);
      struct {
        Vec o, e;
        float r;
      } bd{};
      uintptr_t comp = GetObj(v.vol, "CollisionComponent");
      if (comp) ReadAt(comp, "Bounds", bd);
      auto in = g_inVol.find(v.vol);
      snprintf(b, sizeof b, "STREAMVOL %s at (%.0f %.0f %.0f) bounds (%.0f %.0f %.0f)+-(%.0f %.0f %.0f) Dante inside %d disabled %d usage %d levels %zu | %s",
               ue3::ObjName(v.vol).c_str(), loc.x, loc.y, loc.z, bd.o.x, bd.o.y, bd.o.z, bd.e.x, bd.e.y, bd.e.z,
               in != g_inVol.end() ? in->second : -1, GetBool(v.vol, "bDisabled"), (int)game::GetByte(v.vol, "StreamingUsage"),
               v.levels.size(), v.label.c_str());
      out.push_back(b);
    }
  if (what == "triggers")
    for (const Trigger& t : g_triggers) {
      Vec loc{};
      ActorLoc(t.orig, loc);
      snprintf(b, sizeof b, "%-9s %s <- %s %s at (%.0f %.0f %.0f) via %s enabled %d count %d/%d %s",
               t.kind == TKind::Arena ? "ARENA" : t.kind == TKind::Cutscene ? "CUTSCENE" : t.kind == TKind::Loading ? "LOADING" : "other",
               ue3::ObjName(t.ev).c_str(),
               ue3::ClassNameOf(t.orig).c_str(), ue3::ObjName(t.orig).c_str(), loc.x, loc.y, loc.z, t.path.c_str(),
               GetBool(t.ev, "bEnabled"), GetInt(t.ev, "TriggerCount"), GetInt(t.ev, "MaxTriggerCount"), t.loads.c_str());
      out.push_back(b);
    }
  return out;
}

}  // namespace visuals
