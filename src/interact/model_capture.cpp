// 8h: the hand editor's model capture (see model_capture.h).
#include "interact/model_capture.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

#include "core/mod.h"
#include "core/ue_reflect.h"
#include "diagnostics/log.h"
#include "input/xr_session.h"
#include "body/sam_hands.h"
#include "interact/grab_takedown.h"
#include "interact/throwing.h"
#include "weapons/weapons.h"

namespace scctvr::camera {
bool WorldToTracking(const xrmath::Vec3& world, xrmath::Vec3& xrPos);
uintptr_t LastController();
}

namespace scctvr::modelcap {
namespace {

using xrmath::Quat;
using xrmath::Vec3;

// --- Render side: draws noted per frame, and the asked-for draws copied ---------------------------------------------
constexpr int kMaxSets = 16;
int g_recSet = -1;  // The set this frame's draws go into (-1: none).
std::vector<uint64_t> g_sets[kMaxSets];
bool g_setDone[kMaxSets] = {};
bool g_capturing = false, g_capDone = false;
std::set<uint64_t> g_want;
std::vector<RawDraw> g_items, g_hands;

// --- Game side --------------------------------------------------------------------------------------------------
struct Job {
  int hand = -1;
  bool gun = false, lock = false;  // lock: a lock-on pose (ledge, pipe, ladder, guard), no item to move.
  bool mag = false;                // 8n: a magazine in hand.
  bool knife = false;              // 8p: the knife in hand.
  bool empty = false;              // 9b: nothing in either hand - Sam's hands alone (their joints set in the editor).
  std::string name, keys;
  Quat baseQ{0, 0, 0, 1}, adjQ{0, 0, 0, 1};
  Vec3 baseT{}, adjT{};
  std::vector<uintptr_t> actors;
  std::string grab;  // lock: the grab (ledge / pipe / ladder / guard).
  bool locked[2] = {false, false};
  handpal::Affine bone[2];  // lock: each locked hand's animated frame (world).
  // 8l: a rifle's front hand - which hand, the gun's frame against the item frame, the hand in the gun's frame.
  int supHand = -1;
  Quat supGunQ{0, 0, 0, 1}, supQ{0, 0, 0, 1};
  Vec3 supGunT{}, supT{};
};
std::vector<Job> g_jobs;
std::vector<std::pair<uintptr_t, int>> g_actors;  // Every actor to tell apart, and its job.
std::vector<uint32_t> g_hiddenWas;
int g_state = 0;  // 0 idle, 1 recording sets, 2 copying, 3 writing.
int g_set = 0, g_wait = 0;
int g_hiddenWord = -2;
uint32_t g_hiddenMask = 0;

void Status(const char* fmt, ...) {
  char buf[512];
  va_list a;
  va_start(a, fmt);
  vsnprintf(buf, sizeof buf, fmt, a);
  va_end(a);
  LOG_I("modelcap", "%s", buf);
  const std::wstring dir = mod::DataDir() + L"\\models";
  CreateDirectoryW(dir.c_str(), nullptr);
  FILE* f = nullptr;
  if (!_wfopen_s(&f, (dir + L"\\last_capture.txt").c_str(), L"wb") && f) fputs(buf, f), fclose(f);
}

void SetHidden(uintptr_t actor, bool hidden, uint32_t was) {
  if (g_hiddenWord < 0 || !ue::IsLive(actor)) return;
  uint32_t& w = *reinterpret_cast<uint32_t*>(actor + g_hiddenWord);
  w = hidden ? (was | g_hiddenMask) : was;
}
void RestoreAll() {
  for (size_t i = 0; i < g_actors.size() && i < g_hiddenWas.size(); ++i) SetHidden(g_actors[i].first, false, g_hiddenWas[i]);
}
void Abort(const char* why) {
  RestoreAll();
  g_recSet = -1, g_capturing = false, g_want.clear();
  handpal::SetExportWanted(false);
  g_state = 0;
  Status("Capture failed: %s", why);
}

// --- Writing ------------------------------------------------------------------------------------------------------
struct Out {
  std::string s;
  void F(const char* fmt, ...) {
    char buf[256];
    va_list a;
    va_start(a, fmt);
    const int n = vsnprintf(buf, sizeof buf, fmt, a);
    va_end(a);
    if (n > 0) s.append(buf, std::min<int>(n, sizeof buf - 1));
  }
  void Num(double v) { F("%.6g", std::isfinite(v) ? v : 0.0); }
  void Vec(const Vec3& v) { s += '[', Num(v.x), s += ',', Num(v.y), s += ',', Num(v.z), s += ']'; }
  void Q(const Quat& q) { s += '[', Num(q.x), s += ',', Num(q.y), s += ',', Num(q.z), s += ',', Num(q.w), s += ']'; }
  void Aff(const handpal::Affine& a) {  // Rows: [m00 m01 m02 t0, m10 .., m20 ..]
    s += '[';
    for (int i = 0; i < 3; ++i)
      for (int j = 0; j < 4; ++j) {
        if (i || j) s += ',';
        Num(j < 3 ? a.m[i][j] : a.t[i]);
      }
    s += ']';
  }
  void Str(const std::string& v) {
    s += '"';
    for (char c : v) {
      if (c == '"' || c == '\\') s += '\\';
      if (static_cast<unsigned char>(c) >= 32) s += c;
    }
    s += '"';
  }
};

bool ReadPos(const RawDraw& d, size_t i, Vec3& p) {
  const size_t at = i * d.stride + d.posOffset;
  if (at + 12 > d.verts.size()) return false;
  if (d.posType != 2 && d.posType != 3) return false;  // FLOAT3 / FLOAT4.
  const float* f = reinterpret_cast<const float*>(&d.verts[at]);
  p = {f[0], f[1], f[2]};
  return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
}

void Blend(const RawDraw& d, size_t i, int ids[4], double w[4]) {
  for (int k = 0; k < 4; ++k) ids[k] = -1, w[k] = 0;
  const uint8_t* v = &d.verts[i * d.stride];
  if (d.idxOffset >= 0) {
    const uint8_t* p = v + d.idxOffset;
    const int color[4] = {p[2], p[1], p[0], p[3]};  // D3DCOLOR reaches the shader as (r, g, b, a).
    for (int k = 0; k < 4; ++k) {
      const int id = d.idxType == 4 /* D3DCOLOR */ ? color[k] : p[k];
      ids[k] = id < 19 ? id : id % 3 == 0 && id / 3 < 19 ? id / 3 : -1;  // A slot, or a register number (3 a slot).
    }
  } else {
    ids[0] = 0;
  }
  if (d.wOffset >= 0) {
    const uint8_t* p = v + d.wOffset;
    if (d.wType >= 0 && d.wType <= 3) {  // FLOAT1..4
      const int n = d.wType + 1;
      double s = 0;
      for (int k = 0; k < n; ++k) w[k] = reinterpret_cast<const float*>(p)[k], s += w[k];
      if (n < 4) w[n] = std::max(0.0, 1.0 - s);
    } else {
      const int color[4] = {p[2], p[1], p[0], p[3]};
      for (int k = 0; k < 4; ++k) w[k] = (d.wType == 4 ? color[k] : p[k]) / 255.0;
    }
  } else {
    w[0] = 1;
  }
}

// World -> tracking as one affine map (the mapping is a yaw, a scale and a shift).
bool TrackFromWorld(handpal::Affine& a) {
  const Vec3 base{0, 0, 0};
  Vec3 o, ex, ey, ez;
  if (!camera::WorldToTracking(base, o) || !camera::WorldToTracking({100, 0, 0}, ex) || !camera::WorldToTracking({0, 100, 0}, ey) ||
      !camera::WorldToTracking({0, 0, 100}, ez))
    return false;
  const Vec3 cols[3] = {xrmath::Sub(ex, o), xrmath::Sub(ey, o), xrmath::Sub(ez, o)};
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j) a.m[i][j] = (&cols[j].x)[i] / 100.0;
    a.t[i] = (&o.x)[i];
  }
  return true;
}

// A skinned draw's vertex posed by its palette (3 registers a slot, rows of 3x4), then palette space -> world.
Vec3 SkinToWorld(const RawDraw& d, size_t i, const Vec3& v) {
  int ids[4];
  double w[4];
  Blend(d, i, ids, w);
  Vec3 o{0, 0, 0};
  for (int k = 0; k < 4; ++k) {
    if (ids[k] < 0 || w[k] <= 0) continue;
    const float* r0 = d.palette[ids[k] * 3], *r1 = d.palette[ids[k] * 3 + 1], *r2 = d.palette[ids[k] * 3 + 2];
    o.x += w[k] * (v.x * r0[0] + v.y * r0[1] + v.z * r0[2] + r0[3]);
    o.y += w[k] * (v.x * r1[0] + v.y * r1[1] + v.z * r1[2] + r1[3]);
    o.z += w[k] * (v.x * r2[0] + v.y * r2[1] + v.z * r2[2] + r2[3]);
  }
  return handpal::Apply(d.worldFromPalette, o);
}

// The level's other character nearest `p` (world), within `range` units - the guard being held.
uintptr_t NearestPawn(uintptr_t controller, const Vec3& p, double range) {
  static const int offLevel = ue::OffsetOf("Actor", "Level"), offList = ue::OffsetOf("LevelInfo", "ControllerList"),
                   offNext = ue::OffsetOf("Controller", "nextController"), offPawn = ue::OffsetOf("Controller", "Pawn"),
                   offLoc = ue::OffsetOf("Actor", "Location");
  if (offLevel < 0 || offList < 0 || offNext < 0 || offPawn < 0 || offLoc < 0) return 0;
  const uintptr_t level = ue::Read<uintptr_t>(controller + offLevel);
  uintptr_t best = 0, c = level ? ue::Read<uintptr_t>(level + offList) : 0;
  for (int n = 0; c && n < 128; ++n, c = ue::Read<uintptr_t>(c + offNext)) {
    const uintptr_t pawn = c == controller ? 0 : ue::Read<uintptr_t>(c + offPawn);
    if (!pawn) continue;
    const double d = std::hypot(std::hypot(ue::Read<float>(pawn + offLoc) - p.x, ue::Read<float>(pawn + offLoc + 4) - p.y),
                                ue::Read<float>(pawn + offLoc + 8) - p.z);
    if (d < range) range = d, best = pawn;
  }
  return best;
}

// UE rotator -> its axes (FRotationMatrix rows: forward, right, up).
void RotAxes(const int32_t r[3], Vec3 ax[3]) {
  const double k = 3.14159265358979323846 / 32768.0;
  const double p = r[0] * k, y = r[1] * k, l = r[2] * k;
  const double sp = std::sin(p), cp = std::cos(p), sy = std::sin(y), cy = std::cos(y), sr = std::sin(l), cr = std::cos(l);
  ax[0] = {cp * cy, cp * sy, sp};
  ax[1] = {sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp};
  ax[2] = {-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp};
}

// An actor's model space -> world (UE2 LocalToWorld: -PrePivot, scale, rotate, Location).
struct ActorXf {
  Vec3 loc{}, ax[3], scale{1, 1, 1}, pivot{};
  Vec3 Apply(const Vec3& v) const {
    const Vec3 s{(v.x - pivot.x) * scale.x, (v.y - pivot.y) * scale.y, (v.z - pivot.z) * scale.z};
    return {loc.x + ax[0].x * s.x + ax[1].x * s.y + ax[2].x * s.z, loc.y + ax[0].y * s.x + ax[1].y * s.y + ax[2].y * s.z,
            loc.z + ax[0].z * s.x + ax[1].z * s.y + ax[2].z * s.z};
  }
};
ActorXf ReadXf(uintptr_t a) {
  static const int offLoc = ue::OffsetOf("Actor", "Location"), offRot = ue::OffsetOf("Actor", "Rotation"),
                   offScale = ue::OffsetOf("Actor", "DrawScale"), offScale3 = ue::OffsetOf("Actor", "DrawScale3D"),
                   offPivot = ue::OffsetOf("Actor", "PrePivot");
  ActorXf x;
  auto vec = [&](int off, Vec3 def) {
    return off < 0 ? def : Vec3{ue::Read<float>(a + off), ue::Read<float>(a + off + 4), ue::Read<float>(a + off + 8)};
  };
  x.loc = vec(offLoc, {});
  int32_t r[3] = {0, 0, 0};
  if (offRot >= 0)
    for (int i = 0; i < 3; ++i) r[i] = ue::Read<int32_t>(a + offRot + 4 * i);
  RotAxes(r, x.ax);
  const double s = offScale >= 0 ? ue::Read<float>(a + offScale) : 1.0;
  const Vec3 s3 = vec(offScale3, {1, 1, 1});
  x.scale = {s * s3.x, s * s3.y, s * s3.z};
  x.pivot = vec(offPivot, {});
  return x;
}

std::string FileName(const Job& j) {
  std::string n = j.name;
  if (!j.lock && !j.empty) n += j.hand == 0 ? " (left hand)" : " (right hand)";  // 8p: guns too (each hand has its own placement)
  std::string out;
  for (char c : n) out += (std::isalnum(static_cast<unsigned char>(c)) || c == ' ' || c == '-' || c == '(' || c == ')') ? c : '_';
  return out;
}

void WriteHands(Out& o, const handpal::Affine& trackFromWorld) {
  o.s += "\"hands\":[";
  std::set<uint64_t> seen;
  bool first = true;
  for (const RawDraw& d : g_hands) {
    if (!seen.insert(d.key).second || !d.hand.valid) continue;
    const handpal::HandExport& e = d.hand;
    // Vertices of hand slots only (every weight on a hand slot), and the triangles made of them.
    const size_t n = d.stride ? d.verts.size() / d.stride : 0;
    std::vector<int> remap(n, -1);
    std::vector<size_t> keep;
    for (size_t i = 0; i < n; ++i) {
      int ids[4];
      double w[4];
      Blend(d, i, ids, w);
      bool hand = false, other = false;
      for (int k = 0; k < 4; ++k)
        if (w[k] > 0.001) (ids[k] >= 0 && e.slotHand[ids[k]] >= 0 ? hand : other) = true;
      Vec3 p;
      if (hand && !other && ReadPos(d, i, p)) remap[i] = static_cast<int>(keep.size()), keep.push_back(i);
    }
    std::vector<uint32_t> tris;
    for (size_t t = 0; t + 2 < d.tris.size(); t += 3)
      if (remap[d.tris[t]] >= 0 && remap[d.tris[t + 1]] >= 0 && remap[d.tris[t + 2]] >= 0)
        tris.insert(tris.end(), {uint32_t(remap[d.tris[t]]), uint32_t(remap[d.tris[t + 1]]), uint32_t(remap[d.tris[t + 2]])});
    if (tris.empty()) continue;
    if (!first) o.s += ',';
    first = false;
    o.s += "{\"chunk\":", o.F("%llu", static_cast<unsigned long long>(d.key));
    o.s += ",\"track_from_palette\":", o.Aff(handpal::Mul(trackFromWorld, e.worldFromPal));
    o.s += ",\"pos\":[";
    for (size_t i = 0; i < keep.size(); ++i) {
      Vec3 p;
      ReadPos(d, keep[i], p);
      if (i) o.s += ',';
      o.Num(p.x), o.s += ',', o.Num(p.y), o.s += ',', o.Num(p.z);
    }
    o.s += "],\"skin\":[";  // Per vertex: 4 slots, 4 weights.
    for (size_t i = 0; i < keep.size(); ++i) {
      int ids[4];
      double w[4];
      Blend(d, keep[i], ids, w);
      if (i) o.s += ',';
      o.F("%d,%d,%d,%d,", ids[0], ids[1], ids[2], ids[3]), o.Num(w[0]), o.s += ',', o.Num(w[1]), o.s += ',', o.Num(w[2]), o.s += ',', o.Num(w[3]);
    }
    o.s += "],\"tri\":[";
    for (size_t i = 0; i < tris.size(); ++i) o.F(i ? ",%u" : "%u", tris[i]);
    o.s += "],\"slots\":[";
    for (int s = 0; s < 19; ++s) {
      handpal::Affine m;
      for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) m.m[i][j] = e.edited[s * 3 + i][j];
        m.t[i] = e.edited[s * 3 + i][3];
      }
      if (s) o.s += ',';
      o.F("{\"hand\":%d,\"finger\":%d,\"knuckle\":%d,\"tip\":%d,\"m\":", e.slotHand[s], e.slotFinger[s], e.slotKnuckle[s] ? 1 : 0, e.slotTip[s] ? 1 : 0);
      o.Aff(m);
      if (e.slotFinger[s] >= 0) o.s += ",\"rel0\":", o.Aff(e.rel0[s]);
      o.s += '}';
    }
    o.s += "],\"rig\":[";
    for (int k = 0; k < 2; ++k) {
      if (k) o.s += ',';
      o.F("{\"pinned\":%s,\"own_fingers\":%s,\"palm\":", e.pinned[k] ? "true" : "false", e.ownFingers[k] ? "true" : "false");
      o.Aff(e.palm[k]);
      o.s += ",\"curl\":[";
      for (int f = 0; f < 4; ++f) o.s += f ? "," : "", o.Num(e.curl[k][f]);
      o.s += "],\"joints\":[";
      for (int f = 0; f < 4; ++f)
        for (int j = 0; j < 2; ++j) {
          if (f || j) o.s += ',';
          if (!e.haveJoint[k][f][j]) {
            o.s += "null";
            continue;
          }
          o.s += "{\"angle\":", o.Num(e.jointAngle[k][f][j]), o.s += ",\"axis\":", o.Vec(e.jointAxis[k][f][j]);
          o.s += ",\"pivot\":", o.Vec(e.jointPivot[k][f][j]), o.s += '}';
        }
      o.s += "]";
      if (e.haveKnuckles[k]) {  // 9b: his knuckles and the palm's normal (still-pose space), for spreading fingers
        o.s += ",\"knuckles\":[";
        for (int f = 0; f < 4; ++f) o.s += f ? "," : "", o.Vec(e.knuckle[k][f]);
        o.s += "],\"palm_normal\":", o.Vec(e.palmNormal[k]);
      }
      o.s += "}";
    }
    o.s += "]}";
  }
  o.s += ']';
  if (!g_hands.empty()) {
    const handpal::HandExport& e = g_hands.front().hand;
    o.F(",\"finger_degrees\":{\"knuckle\":%.3f,\"tip\":%.3f,\"thumb\":%.3f,\"left_sign\":%.3f,\"pinky_spread\":%.3f,\"length\":[%.3f,%.3f,%.3f,%.3f]}", e.knuckleDeg, e.tipDeg, e.thumbDeg, e.leftSign,
          e.pinkySpreadDeg, e.fingerLen[0], e.fingerLen[1], e.fingerLen[2], e.fingerLen[3]);
  }
}

Vec3 AddPt(const Vec3& a, const Vec3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
// 8n (user: "the model viewer when it comes to lock on climbing and holding shows the hands but not a representation of
// the item I'm supposed to be holding onto"): a ledge, pipe or ladder is the level itself, not an item to copy, so a
// stand-in is drawn where the hand took hold - the anchor's z axis runs along the thing gripped (SnapToHold): a pipe
// (6 cm across, 1 m long), a ladder's rung (3.5 cm, 50 cm) or a ledge (a block whose top edge is the line, 40 cm deep,
// away from the head, 50 cm down). Tracking space, metres.
struct Mesh {
  std::vector<Vec3> pos;
  std::vector<uint32_t> tri;
};
// A closed-side cylinder from `p0` to `p1`, radius r, added to m.
void Cylinder(Mesh& m, const Vec3& p0, const Vec3& p1, double r) {
  const Vec3 d = xrmath::Normalize(xrmath::Sub(p1, p0));
  const Vec3 a = xrmath::Normalize(xrmath::Cross(d, std::fabs(d.y) < 0.9 ? Vec3{0, 1, 0} : Vec3{1, 0, 0}));
  const Vec3 b = xrmath::Cross(d, a);
  constexpr int kSeg = 12;
  const uint32_t base = static_cast<uint32_t>(m.pos.size());
  for (int end = 0; end < 2; ++end)
    for (int s = 0; s < kSeg; ++s) {
      const double ang = 2 * xrmath::kPi * s / kSeg;
      m.pos.push_back(AddPt(end ? p1 : p0, AddPt(xrmath::Scale(a, r * std::cos(ang)), xrmath::Scale(b, r * std::sin(ang)))));
    }
  for (uint32_t s = 0; s < kSeg; ++s) {
    const uint32_t n = (s + 1) % kSeg;
    m.tri.insert(m.tri.end(), {base + s, base + n, base + kSeg + n, base + s, base + kSeg + n, base + kSeg + s});
  }
}
Mesh StandIn(const std::string& grab, const Vec3& o, Vec3 line) {
  Mesh m;
  line = xrmath::Normalize(line);
  // 8p (user: "for the model grabber make it so there's a stand in for the whole ladder"): two rails and rungs (the
  // gripped one through the hand, the rest body.ladder_rung_units apart - where the hands snap), 2.2 m of it.
  if (grab == "ladder") {
    line.y = 0;
    line = xrmath::Length(line) > 1e-3 ? xrmath::Normalize(line) : Vec3{1, 0, 0};
    const double rung = std::max(0.05, mod::Cfg()->GetFloat("body.ladder_rung_units", 32) / 100.0), half = 0.22, below = 1.2, above = 1.0;
    for (int side = -1; side <= 1; side += 2) {
      const Vec3 x = AddPt(o, xrmath::Scale(line, side * half));
      Cylinder(m, AddPt(x, {0, -below, 0}), AddPt(x, {0, above, 0}), 0.02);
    }
    for (double y = -std::floor(below / rung) * rung; y <= above; y += rung)
      Cylinder(m, AddPt(o, {-line.x * half, y, -line.z * half}), AddPt(o, {line.x * half, y, line.z * half}), 0.0175);
    return m;
  }
  if (grab == "ledge") {
    const Vec3 headP = xr::Head().position;
    Vec3 away = xrmath::Sub(o, headP);
    away.y = 0;
    away = xrmath::Sub(away, xrmath::Scale(line, xrmath::Dot(away, line)));
    away = xrmath::Length(away) > 1e-3 ? xrmath::Normalize(away) : xrmath::Normalize(xrmath::Cross({0, 1, 0}, line));
    const Vec3 down{0, -1, 0};
    const Vec3 top = AddPt(o, {0, 0.02, 0});
    const double half = 0.6, deep = 0.4, tall = 0.5;
    for (int i = 0; i < 8; ++i) {  // Corners: along (+/-), away (0/deep), down (0/tall).
      Vec3 p = AddPt(top, xrmath::Scale(line, (i & 1) ? half : -half));
      p = AddPt(p, xrmath::Scale(away, (i & 2) ? deep : 0));
      p = AddPt(p, xrmath::Scale(down, (i & 4) ? tall : 0));
      m.pos.push_back(p);
    }
    const uint32_t f[12][3] = {{0, 1, 3}, {0, 3, 2}, {4, 6, 7}, {4, 7, 5}, {0, 4, 5}, {0, 5, 1},
                               {2, 3, 7}, {2, 7, 6}, {0, 2, 6}, {0, 6, 4}, {1, 5, 7}, {1, 7, 3}};
    for (const auto& t : f) m.tri.insert(m.tri.end(), {t[0], t[1], t[2]});
    return m;
  }
  const bool pipe = grab == "pipe";
  const double r = pipe ? 0.03 : 0.0175, half = pipe ? 0.5 : 0.25;
  const Vec3 a = xrmath::Normalize(xrmath::Cross(line, std::fabs(line.y) < 0.9 ? Vec3{0, 1, 0} : Vec3{1, 0, 0}));
  const Vec3 b = xrmath::Cross(line, a);
  constexpr int kSeg = 12;
  for (int end = 0; end < 2; ++end)
    for (int s = 0; s < kSeg; ++s) {
      const double ang = 2 * xrmath::kPi * s / kSeg;
      Vec3 p = AddPt(o, xrmath::Scale(line, end ? half : -half));
      p = AddPt(p, AddPt(xrmath::Scale(a, r * std::cos(ang)), xrmath::Scale(b, r * std::sin(ang))));
      m.pos.push_back(p);
    }
  for (uint32_t s = 0; s < kSeg; ++s) {
    const uint32_t n = (s + 1) % kSeg;
    m.tri.insert(m.tri.end(), {s, n, kSeg + n, s, kSeg + n, kSeg + s});
  }
  return m;
}
void WriteJobs(const std::vector<std::vector<uint64_t>>& actorKeys) {
  handpal::Affine t2w;
  if (!TrackFromWorld(t2w)) return Abort("the view's mapping isn't ready (look around in the game and try again)");
  int written = 0;
  std::string names;
  for (size_t j = 0; j < g_jobs.size(); ++j) {
    const Job& job = g_jobs[j];
    Out o;
    o.s += "{\"format\":1,\"name\":", o.Str(job.name);
    o.F(",\"kind\":\"%s\",\"hand\":%d,\"keys\":", job.gun ? "gun" : job.mag ? "mag" : job.knife ? "knife" : job.lock ? "lock" : job.empty ? "hands" : "throwable", job.hand);
    o.Str(job.keys);
    o.s += ",\"base\":{\"q\":", o.Q(job.baseQ), o.s += ",\"t\":", o.Vec(job.baseT), o.s += "}";
    o.s += ",\"adjust\":{\"q\":", o.Q(job.adjQ), o.s += ",\"t\":", o.Vec(job.adjT), o.s += "}";
    if (job.supHand >= 0)
      o.s += ",\"support\":{\"hand\":", o.F("%d", job.supHand), o.s += ",\"gun\":{\"q\":", o.Q(job.supGunQ), o.s += ",\"t\":", o.Vec(job.supGunT),
      o.s += "},\"q\":", o.Q(job.supQ), o.s += ",\"t\":", o.Vec(job.supT), o.s += "}";
    for (int k = 0; k < 2; ++k) {
      const xr::HeadPose& g = xr::Hand(k).grip;
      o.F(",\"grip_%s\":{\"q\":", k ? "right" : "left"), o.Q(g.orientation), o.s += ",\"t\":", o.Vec(g.position), o.s += "}";
    }
    if (job.lock) {  // Each locked hand: its animated frame (tracking: to the fingers, to the thumb, across) and offset.
      o.s += ",\"lock\":[";
      for (int k = 0; k < 2; ++k) {
        if (k) o.s += ',';
        if (!job.locked[k]) {
          o.s += "null";
          continue;
        }
        const handpal::Affine b = handpal::Mul(t2w, job.bone[k]);
        Vec3 ax[3];
        for (int c = 0; c < 3; ++c) ax[c] = xrmath::Normalize({b.m[0][c], b.m[1][c], b.m[2][c]});
        const std::string key = job.keys + (k ? "r_" : "l_");
        auto cfg = mod::Cfg();
        o.s += "{\"axes\":[", o.Vec(ax[0]), o.s += ',', o.Vec(ax[1]), o.s += ',', o.Vec(ax[2]), o.s += "],\"origin\":", o.Vec({b.t[0], b.t[1], b.t[2]});
        o.s += ",\"offset\":{\"q\":", o.Q({cfg->GetFloat(key + "qx", 0), cfg->GetFloat(key + "qy", 0), cfg->GetFloat(key + "qz", 0), cfg->GetFloat(key + "qw", 1)});
        o.s += ",\"t\":", o.Vec({cfg->GetFloat(key + "x", 0) / 100, cfg->GetFloat(key + "y", 0) / 100, cfg->GetFloat(key + "z", 0) / 100}), o.s += "}}";
      }
      o.s += ']';
    }
    o.s += ",\"item\":[";
    size_t tris = 0;
    Vec3 sum{};
    size_t count = 0;
    bool firstPart = true;
    for (size_t a = 0; a < g_actors.size(); ++a) {
      if (g_actors[a].second != static_cast<int>(j) || !ue::IsLive(g_actors[a].first)) continue;
      const ActorXf xf = ReadXf(g_actors[a].first);
      for (const RawDraw& d : g_items) {
        if (std::find(actorKeys[a].begin(), actorKeys[a].end(), d.key) == actorKeys[a].end()) continue;
        const size_t n = d.stride ? d.verts.size() / d.stride : 0;
        std::vector<Vec3> pts(n);
        bool ok = n > 0 && !(d.stride == 36 && !d.skinned);  // A skinned draw needs its palette placed.
        for (size_t i = 0; i < n && ok; ++i) {
          Vec3 p;
          ok = ReadPos(d, i, p);
          pts[i] = handpal::Apply(t2w, d.skinned ? SkinToWorld(d, i, p) : xf.Apply(p));
        }
        if (!ok) {
          LOG_W("modelcap", "%s: a draw's positions aren't plain floats (type %d) - left out", ue::ObjName(g_actors[a].first).c_str(), d.posType);
          continue;
        }
        if (!firstPart) o.s += ',';
        firstPart = false;
        o.s += "{\"actor\":", o.Str(ue::ObjName(g_actors[a].first)), o.s += ",\"pos\":[";
        for (size_t i = 0; i < n; ++i) {
          if (i) o.s += ',';
          o.Num(pts[i].x), o.s += ',', o.Num(pts[i].y), o.s += ',', o.Num(pts[i].z);
          sum = {sum.x + pts[i].x, sum.y + pts[i].y, sum.z + pts[i].z}, ++count;
        }
        o.s += "],\"tri\":[";
        for (size_t i = 0; i < d.tris.size(); ++i) o.F(i ? ",%u" : "%u", d.tris[i]);
        o.s += "]}";
        tris += d.tris.size() / 3;
      }
    }
    if (job.lock && job.grab != "guard" && job.grab != "carry") {  // 8n: the thing gripped, as a stand-in, at the first locked hand.
      for (int k = 0; k < 2; ++k) {
        if (!job.locked[k]) continue;
        const handpal::Affine b = handpal::Mul(t2w, job.bone[k]);
        const Mesh m = StandIn(job.grab, {b.t[0], b.t[1], b.t[2]}, {b.m[0][2], b.m[1][2], b.m[2][2]});
        if (!firstPart) o.s += ',';
        firstPart = false;
        o.s += "{\"actor\":", o.Str("stand-in " + job.grab + " (not the game's model)"), o.s += ",\"standin\":true,\"pos\":[";
        for (size_t i = 0; i < m.pos.size(); ++i) {
          if (i) o.s += ',';
          o.Num(m.pos[i].x), o.s += ',', o.Num(m.pos[i].y), o.s += ',', o.Num(m.pos[i].z);
        }
        o.s += "],\"tri\":[";
        for (size_t i = 0; i < m.tri.size(); ++i) o.F(i ? ",%u" : "%u", m.tri[i]);
        o.s += "]}";
        tris += m.tri.size() / 3;
        break;
      }
    }
    o.s += "],";
    WriteHands(o, t2w);
    o.s += "}\n";
    if (!tris && !((job.lock || job.empty) && !g_hands.empty())) {
      LOG_W("modelcap", "%s: none of its draws were found", job.name.c_str());
      continue;
    }
    const Vec3 c = count ? xrmath::Scale(sum, 1.0 / count) : xr::Hand(job.hand).grip.position;
    const double away = xrmath::Length(xrmath::Sub(c, xr::Hand(job.hand).grip.position));
    LOG_I("modelcap", "%s: %zu triangles, centre %.2f m from the hand%s, %zu hand draws", job.name.c_str(), tris, away,
          away > 0.6 ? " (too far - its transform may be off)" : "", g_hands.size());
    const std::wstring dir = mod::DataDir() + L"\\models";
    CreateDirectoryW(dir.c_str(), nullptr);
    const std::string fn = FileName(job);
    const std::wstring path = dir + L"\\" + std::wstring(fn.begin(), fn.end()) + L".json";
    FILE* f = nullptr;
    if (!_wfopen_s(&f, path.c_str(), L"wb") && f) {
      fwrite(o.s.data(), 1, o.s.size(), f), fclose(f);
      ++written, names += (names.empty() ? "" : ", ") + fn;
    }
  }
  if (written) Status("Captured: %s", names.c_str());
  else Status("Capture failed: the item's model couldn't be read (see SCCTVR.log)");
}

}  // namespace

uint64_t DrawKeyOf(const void* vb, int baseVertex, unsigned startIndex, unsigned primCount) {
  uint64_t h = reinterpret_cast<uintptr_t>(vb);
  h = h * 1000003u ^ static_cast<uint32_t>(baseVertex);
  h = h * 1000003u ^ startIndex;
  h = h * 1000003u ^ primCount;
  return h;
}
bool Recording() { return g_recSet >= 0 || g_capturing; }
bool Busy() { return g_state != 0; }
bool g_capDrew = false;  // 8k: a draw seen while capturing (the Present at the start of a Draw comes before its draws).
void NoteDraw(uint64_t key) {
  if (g_capturing) g_capDrew = true;
  if (g_recSet < 0) return;
  std::vector<uint64_t>& s = g_sets[g_recSet];
  if (std::find(s.begin(), s.end(), key) == s.end() && s.size() < 20000) s.push_back(key);
}
bool WantsDraw(uint64_t key) {
  if (!g_capturing || !g_want.count(key)) return false;
  for (const RawDraw& d : g_items)
    if (d.key == key) return false;
  return true;
}
void AddItemDraw(RawDraw&& d) { g_items.push_back(std::move(d)); }
bool WantsHands() { return g_capturing && g_hands.size() < 32; }
void AddHandDraw(RawDraw&& d) { g_hands.push_back(std::move(d)); }
void OnPresent() {
  if (g_recSet >= 0 && !g_sets[g_recSet].empty()) g_setDone[g_recSet] = true, g_recSet = -1;
  // 8k (user: "Still nothing with the bottle"; the log: 1 draw of the item known, none copied): the game presents the last
  // image at the start of each Draw, so the capture ended before its frame was drawn. It ends once it has seen a draw.
  if (g_capturing && g_capDrew) g_capDone = true, g_capturing = false, g_capDrew = false, handpal::SetExportWanted(false);
}

void Tick(uintptr_t controller) {
  (void)controller;
  static double last = -1e9;
  const double ask = mod::Cfg()->GetFloat("diag.capture_models", 0);
  if (last == -1e9) last = ask;
  const bool asked = ask != last;
  last = ask;
  if (asked && g_state == 0) {
    g_jobs.clear(), g_actors.clear(), g_hiddenWas.clear(), g_items.clear(), g_hands.clear(), g_want.clear();
    for (int k = 0; k < 2; ++k) {
      Job j;
      j.hand = k;
      if (weapons::CaptureFrame(k, j.baseQ, j.baseT, j.adjQ, j.adjT, j.keys, j.name, j.actors)) {
        j.gun = true;
        if (!weapons::SupportFrame(j.supHand, j.supGunQ, j.supGunT, j.supQ, j.supT)) j.supHand = -1;
      } else if (weapons::CaptureMagFrame(k, j.baseQ, j.baseT, j.adjQ, j.adjT, j.keys, j.name, j.actors)) {
        j.mag = true;  // 8n.
      } else if (takedown::CaptureKnifeFrame(k, j.baseQ, j.baseT, j.adjQ, j.adjT, j.keys, j.name, j.actors)) {
        j.knife = true;  // 8p (user: "make sure the model grabber can pick up the knife").
      } else if (!throwing::CaptureFrame(k, j.baseQ, j.baseT, j.adjQ, j.adjT, j.keys, j.name, j.actors)) {
        continue;
      }
      g_jobs.push_back(j);
    }
    if (g_jobs.empty()) {  // 8h: no item - a lock-on pose (a hand on a ledge, pipe or ladder, or holding a guard)?
      Job j;
      for (int k = 0; k < 2; ++k) {
        std::string grab;
        handpal::Affine off;
        if (!body::LockedOn(k, grab, j.bone[k], off)) continue;
        if (!j.grab.empty() && grab != j.grab) continue;
        j.grab = grab, j.locked[k] = true;
        if (j.hand < 0) j.hand = k;
      }
      if (j.hand >= 0) {
        j.lock = true;
        j.keys = "body.lock_" + j.grab + "_";
        j.name = j.grab == "ledge" ? "Lock-on - ledge" : j.grab == "pipe" ? "Lock-on - pipe" : j.grab == "ladder" ? "Lock-on - ladder" : j.grab == "carry" ? "Lock-on - carrying a body" : "Lock-on - holding a guard";
        if (camera::WorldToTracking({j.bone[j.hand].t[0], j.bone[j.hand].t[1], j.bone[j.hand].t[2]}, j.baseT)) {
          if (j.grab == "guard" || j.grab == "carry")  // The guard's (or carried body's) own model, found by hiding him for a frame like an item.
            if (const uintptr_t guard = NearestPawn(controller, {j.bone[j.hand].t[0], j.bone[j.hand].t[1], j.bone[j.hand].t[2]}, 150)) j.actors = {guard};
          g_jobs.push_back(j);
        }
      }
    }
    // 9b (user: "I wasn't able to adjust sams hands when not holding anything, fix that"): nothing held, nothing gripped -
    // Sam's empty hands are captured on their own, their joints set in the editor as his resting hands (body.pose_empty_*).
    if (g_jobs.empty() && camera::LastController()) {
      Job j;
      j.empty = true, j.hand = 1;
      j.keys = "body.pose_empty_", j.name = "Empty hands";
      const xr::HeadPose& g = xr::Hand(1).grip.valid ? xr::Hand(1).grip : xr::Hand(0).grip;
      if (g.valid) j.baseQ = g.orientation, j.baseT = g.position, g_jobs.push_back(j);
    }
    if (g_jobs.empty()) return Status("Capture failed: hold a gun, a magazine, the knife or a throwable, or grip a ledge, pipe or ladder or hold a guard, in the game first");
    if (g_hiddenWord == -2) {
      g_hiddenWord = -1;
      if (const uintptr_t prop = ue::FindProperty("Actor", "bHidden"))
        g_hiddenWord = ue::PropertyOffset(prop), g_hiddenMask = ue::Read<uint32_t>(prop + ue::GetLayout().propOffset + 0x10);
    }
    if (g_hiddenWord < 0 || !g_hiddenMask) {
      g_hiddenWord = -2;  // 9b: looked for again next time (a launch could miss it, and every capture failed all session).
      return Status("Capture failed: Actor.bHidden not found yet - try again in a moment");
    }
    for (size_t j = 0; j < g_jobs.size(); ++j)
      for (uintptr_t a : g_jobs[j].actors)
        if (g_actors.size() + 2 < kMaxSets) g_actors.push_back({a, static_cast<int>(j)});
    for (const auto& a : g_actors) g_hiddenWas.push_back(ue::Read<uint32_t>(a.first + g_hiddenWord));
    for (auto& s : g_sets) s.clear();
    std::fill(std::begin(g_setDone), std::end(g_setDone), false);
    g_state = 1, g_set = -1, g_wait = 0;
    LOG_I("modelcap", "capturing %zu item(s), %zu actor(s)", g_jobs.size(), g_actors.size());
  }
  if (g_state == 1) {
    // Sets 0 and 1: everything shown; set 2 + i: actor i hidden.
    const int sets = 2 + static_cast<int>(g_actors.size());
    if (g_set >= 0 && !g_setDone[g_set]) {
      if (++g_wait > 120) return Abort("the game drew no frames (is it paused?)");
      return;
    }
    RestoreAll();
    if (++g_set >= sets) {
      g_state = 2;
    } else {
      if (g_set >= 2) {
        const size_t i = g_set - 2;
        SetHidden(g_actors[i].first, true, g_hiddenWas[i]);
      }
      g_recSet = g_set, g_wait = 0;
      return;
    }
  }
  static std::vector<std::vector<uint64_t>> actorKeys;
  if (g_state == 2) {
    actorKeys.assign(g_actors.size(), {});
    for (size_t i = 0; i < g_actors.size(); ++i) {
      for (uint64_t k : g_sets[0])
        if (std::find(g_sets[1].begin(), g_sets[1].end(), k) != g_sets[1].end() &&
            std::find(g_sets[2 + i].begin(), g_sets[2 + i].end(), k) == g_sets[2 + i].end())
          actorKeys[i].push_back(k);
      LOG_I("modelcap", "%s: %zu draws", ue::ObjName(g_actors[i].first).c_str(), actorKeys[i].size());
      if (actorKeys[i].size() > 64) actorKeys[i].clear();  // Not this actor alone (the whole frame changed).
      for (uint64_t k : actorKeys[i]) g_want.insert(k);
    }
    const bool lockOnly = std::all_of(g_jobs.begin(), g_jobs.end(), [](const Job& j) { return j.lock || j.empty; });
    // 9c (user: "Model grabber not grabbing the knife"; the log: "EKnife1: 0 draws" 9 s after an alt-tab made the game's
    // device again): what each frame recorded is logged, and the frames are recorded once more before giving up.
    static int retries = 0;
    if (g_want.empty() && !lockOnly) {
      std::string sizes;
      for (int s = 0; s < 2 + static_cast<int>(g_actors.size()) && s < kMaxSets; ++s) sizes += " " + std::to_string(g_sets[s].size());
      LOG_W("modelcap", "no draws of the item told apart (draws per frame:%s - shown, shown, then each item hidden)%s", sizes.c_str(),
            retries < 1 ? ": recorded again" : "");
      if (retries++ < 1) {
        for (auto& s : g_sets) s.clear();
        std::fill(std::begin(g_setDone), std::end(g_setDone), false);
        g_state = 1, g_set = -1, g_wait = 0;
        return;
      }
      retries = 0;
      return Abort("no draws of the item were found");
    }
    retries = 0;
    g_capturing = true, g_capDone = false, g_wait = 0;
    handpal::SetExportWanted(true);
    g_state = 3;
    return;
  }
  if (g_state == 3) {
    if (!g_capDone) {
      if (++g_wait > 120) Abort("the game drew no frames (is it paused?)");
      return;
    }
    WriteJobs(actorKeys);
    g_items.clear(), g_hands.clear(), g_want.clear();
    g_state = 0;
  }
}

}  // namespace scctvr::modelcap
