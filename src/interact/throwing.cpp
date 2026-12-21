#include "interact/throwing.h"
#include "interact/model_capture.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "core/mod.h"
#include "core/ue_reflect.h"
#include "core/xr_math.h"
#include "debug/debug_menu.h"
#include "diagnostics/log.h"
#include "input/action_map.h"
#include "input/buttons.h"
#include "gestures/gestures.h"
#include "input/xr_session.h"
#include "weapons/weapons.h"

namespace scctvr::camera {
void TurnView(int32_t delta);  // The view turns by this; Sam's body doesn't.
bool CallFunction(uintptr_t object, uintptr_t function, void* parms);
bool TrackingToWorld(const xrmath::Vec3& xrPos, xrmath::Vec3& world);
void FollowView(uintptr_t actor);
void Unfollow(uintptr_t actor);
uintptr_t LastController();
}

namespace scctvr::throwing {
namespace {

using xrmath::Quat;
using xrmath::Vec3;

struct Offsets {
  bool tried = false;
  int pawn = -1, handItem = -1, location = -1, rotation = -1, velocity = -1, physics = -1, base = -1, hiddenWord = -1;
  uint32_t hiddenMask = 0;
  uintptr_t detach = 0, setLocation = 0, setRotation = 0;
} g_off;

int g_expectHand = -1;  // A pickup was just taken by this hand.
DWORD g_expectAt = 0;
uintptr_t g_lastItem = 0;  // The hand item before the pickup.

uintptr_t g_item = 0;  // The throwable held, and by which hand.
int g_hand = -1;
bool g_detached = false, g_gripWas = false;

// 8g (user: "See for thrown objects if you can add something similar to the hand repositioning for guns"): the item's
// place in the hand - its frame against the grip pose. The default holds it like a bottle; a long press of X freezes the
// item where it is, the hand moves to where it should hold it, and a tap of X saves that (input.throw_adjust_*).
struct InHand {
  Quat q{0, 0, 0, 1};
  Vec3 t{0, 0, -0.04};
};
InHand g_saved[2];
bool g_haveSaved[2] = {false, false};  // Saved this session (the settings file catches up a moment later).
struct Freeze {
  bool on = false;
  Quat q{0, 0, 0, 1};  // The item, in tracking space.
  Vec3 t{};
} g_freeze;
Quat g_itemQ{0, 0, 0, 1};  // Where the item was last put (tracking space).
Vec3 g_itemT{};

struct Sample {
  double t;
  Vec3 p;  // Tracking space.
};
constexpr int kSamples = 24;
Sample g_samples[kSamples];
int g_sampleCount = 0, g_sampleNext = 0;

struct Flight {  // A throw set off: waiting for the game to let go of the item, then its start and speed are ours.
  uintptr_t item = 0;
  Vec3 from{}, vel{};
  DWORD since = 0;
  uint8_t physicsWas = 0;
  int32_t aim[3] = {0, 0, 0};
  int32_t viewWas[3] = {0, 0, 0};  // 8h: the controller's turn before the throw (put back after it).
  int32_t viewTurn = 0;            // 8h: the yaw change the throw needed, taken out of the view meanwhile.
  Quat q{0, 0, 0, 1};              // 8i: where the hand let go of it (tracking space): held there until it flies.
  Vec3 t{};
  int hand = -1;                   // 9g: the hand that let go (a throw the game didn't take goes back to it).
  bool gadget = false;             // 9g: a grenade or flare (an inventory gadget), not a picked-up thing.
  bool altTried = false;           // 9g: the game's AltFire tried after its Fire didn't throw the gadget.
} g_flight;
int32_t g_heldYaw = 0;  // 8p: the view's yaw held a moment after a throw (HeldViewYaw).
DWORD g_holdUntil = 0;
// 8k (user: "a weird jitter when letting go of throwables"): the item's place logged each tick from the let-go until 10
// ticks after it flies, to see what jumps (the hand's place, Sam's hand, the game's throw).
Vec3 ReadVec(uintptr_t a, int off);
struct FlightTrace {
  uintptr_t item = 0;
  int ticks = 0, after = -1;
  Vec3 last{};
} g_trace;
void TraceTick(const char* phase) {
  if (!g_trace.item || !ue::IsLive(g_trace.item) || g_trace.ticks > 60) return g_trace = {}, void();
  const Vec3 at = ReadVec(g_trace.item, g_off.location);
  LOG_I("throw", "  tick %d %s: at (%.1f, %.1f, %.1f), moved %.1f units", g_trace.ticks++, phase, at.x, at.y, at.z,
        g_trace.ticks > 1 ? xrmath::Length(xrmath::Sub(at, g_trace.last)) : 0.0);
  g_trace.last = at;
  if (g_trace.after >= 0 && ++g_trace.after > 10) g_trace = {};
}

double Now() {
  static LARGE_INTEGER f{};
  if (!f.QuadPart) QueryPerformanceFrequency(&f);
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return double(c.QuadPart) / double(f.QuadPart);
}

void Resolve() {
  if (g_off.tried) return;
  g_off.tried = true;
  g_off.pawn = ue::OffsetOf("Controller", "Pawn");
  g_off.handItem = ue::OffsetOf("EPawn", "HandItem");
  g_off.location = ue::OffsetOf("Actor", "Location");
  g_off.rotation = ue::OffsetOf("Actor", "Rotation");
  g_off.velocity = ue::OffsetOf("Actor", "Velocity");
  g_off.physics = ue::OffsetOf("Actor", "Physics");
  g_off.base = ue::OffsetOf("Actor", "Base");
  g_off.detach = ue::FindObject("DetachFromBone", "Function", "Actor");
  g_off.setLocation = ue::FindObject("SetLocation", "Function", "Actor");
  g_off.setRotation = ue::FindObject("SetRotation", "Function", "Actor");
  if (const uintptr_t prop = ue::FindProperty("Actor", "bHidden"))
    g_off.hiddenWord = ue::PropertyOffset(prop), g_off.hiddenMask = ue::Read<uint32_t>(prop + ue::GetLayout().propOffset + 0x10);
  LOG_I("throw", "HandItem +%d, Location +%d, Velocity +%d, Physics +%d, DetachFromBone %s, SetLocation %s", g_off.handItem, g_off.location,
        g_off.velocity, g_off.physics, g_off.detach ? "ok" : "MISSING", g_off.setLocation ? "ok" : "MISSING");
}

Vec3 ReadVec(uintptr_t a, int off) {
  const float* f = reinterpret_cast<const float*>(a + off);
  return {f[0], f[1], f[2]};
}
void WriteVec(uintptr_t a, int off, const Vec3& v) {
  float* f = reinterpret_cast<float*>(a + off);
  f[0] = float(v.x), f[1] = float(v.y), f[2] = float(v.z);
}
Vec3 Plus(const Vec3& a, const Vec3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }

Quat AxisQuat(const Vec3& axis, double deg) {
  const double h = deg * xrmath::kPi / 360.0, s = std::sin(h);
  return {axis.x * s, axis.y * s, axis.z * s, std::cos(h)};
}

// The default: held like a bottle - its up (Z) along the fist's tube (the grip's -Z), its front (X) out of the back of the
// hand (the grip's +X for the left hand, -X for the right), then the input.throw_hold_* trims. (The rotation whose columns
// are X = (sx,0,0), Y = Z x X = (0,-sx,0), Z = (0,0,-1): a half turn about X for the left hand, about Y for the right.)
InHand DefaultInHand(int hand) {
  auto cfg = mod::Cfg();
  const Quat b = hand == input::kLeft ? Quat{1, 0, 0, 0} : Quat{0, 1, 0, 0};
  const Quat trim = xrmath::Mul(AxisQuat({0, 0, 1}, cfg->GetFloat("input.throw_hold_yaw_deg", 0)),
                                xrmath::Mul(AxisQuat({0, 1, 0}, cfg->GetFloat("input.throw_hold_pitch_deg", 0)),
                                            AxisQuat({1, 0, 0}, cfg->GetFloat("input.throw_hold_roll_deg", 0))));
  return {xrmath::Mul(b, trim), {0, 0, -0.04}};
}

std::string AdjustKey(int hand) { return std::string("input.throw_adjust_") + (hand == input::kLeft ? "l_" : "r_"); }

InHand PlaceInHand(int hand) {
  {  // 8h: the hand editor writes the settings file too - what was saved here only counts until the file is read again.
    static const void* readFrom = nullptr;
    const void* now = mod::Cfg().get();
    if (readFrom && now != readFrom) g_haveSaved[0] = g_haveSaved[1] = false;
    readFrom = now;
  }
  if (g_haveSaved[hand]) return g_saved[hand];
  auto cfg = mod::Cfg();
  const std::string key = AdjustKey(hand);
  if (cfg->GetFloat(key + "saved", 0) < 0.5) return DefaultInHand(hand);
  InHand h;
  h.t = {cfg->GetFloat(key + "x", 0) / 100, cfg->GetFloat(key + "y", 0) / 100, cfg->GetFloat(key + "z", -4) / 100};
  h.q = {cfg->GetFloat(key + "qx", 0), cfg->GetFloat(key + "qy", 0), cfg->GetFloat(key + "qz", 0), cfg->GetFloat(key + "qw", 1)};
  const double n = std::sqrt(h.q.x * h.q.x + h.q.y * h.q.y + h.q.z * h.q.z + h.q.w * h.q.w);
  if (n < 1e-6) return DefaultInHand(hand);
  h.q = {h.q.x / n, h.q.y / n, h.q.z / n, h.q.w / n};
  return h;
}

// Puts the item at a pose given in tracking space: through the engine (SetLocation / SetRotation, so the renderer knows
// where it is - 8g, user: "they become invisible in the hands sometime": written into its Location only, it was still
// drawn by the place it was picked up in and vanished when that left the view), then the values themselves (a blocked
// SetLocation leaves it behind), and re-placed at each draw for the view's latest mapping (FollowView).
void Place(uintptr_t item, const Quat& q, const Vec3& t) {
  const Vec3 fx = xrmath::Rotate(q, {0.1, 0, 0}), fz = xrmath::Rotate(q, {0, 0, 0.1});
  Vec3 w, wx, wz;
  if (!camera::TrackingToWorld(t, w) || !camera::TrackingToWorld(Plus(t, fx), wx) || !camera::TrackingToWorld(Plus(t, fz), wz)) return;
  const Vec3 X = xrmath::Normalize(xrmath::Sub(wx, w)), Z = xrmath::Normalize(xrmath::Sub(wz, w));
  const double pitch = std::atan2(X.z, std::hypot(X.x, X.y)), yaw = std::atan2(X.y, X.x);
  const double sp = std::sin(pitch), cp = std::cos(pitch), sy = std::sin(yaw), cy = std::cos(yaw);
  const Vec3 Y0{-sy, cy, 0}, Z0{-sp * cy, -sp * sy, cp};  // Unrolled right and up (UE: Z = cos(roll) Z0 + sin(roll) Y0).
  const double roll = std::atan2(Z.x * Y0.x + Z.y * Y0.y + Z.z * Y0.z, Z.x * Z0.x + Z.y * Z0.y + Z.z * Z0.z);
  const int32_t rot[3] = {xrmath::ToUnits(pitch), xrmath::ToUnits(yaw), xrmath::ToUnits(roll)};
  if (g_off.setLocation && g_off.setRotation) {
    struct {
      float loc[3];
      uint32_t noCheck, ret;
    } lp{{float(w.x), float(w.y), float(w.z)}, 1, 0};
    struct {
      int32_t rot[3];
      uint32_t ret;
    } rp{{rot[0], rot[1], rot[2]}, 0};
    camera::CallFunction(item, g_off.setLocation, &lp);
    camera::CallFunction(item, g_off.setRotation, &rp);
  }
  if (!ActorCollides(item)) WriteVec(item, g_off.location, w);  // 9d: never round the engine for one in the collision hash.
  memcpy(reinterpret_cast<void*>(item + g_off.rotation), rot, sizeof rot);
  // 9b (user: "when you grab it the actual model that's used in game is held by the player"): the held item is the game's own
  // actor; it showed only if Actor.bHidden was found at the first look - looked for again every 2 s while missing.
  if (g_off.hiddenWord < 0) {
    static DWORD lastTry = 0;
    if (GetTickCount() - lastTry > 2000) {
      lastTry = GetTickCount();
      if (const uintptr_t prop = ue::FindProperty("Actor", "bHidden"))
        g_off.hiddenWord = ue::PropertyOffset(prop), g_off.hiddenMask = ue::Read<uint32_t>(prop + ue::GetLayout().propOffset + 0x10);
    }
  }
  // 8k: not while the hand editor's capture hides it on purpose (it tells the item's draws by what goes when it's hidden).
  if (g_off.hiddenWord >= 0 && g_off.hiddenMask && !modelcap::Busy()) {  // Shown, whatever the game's hand-item logic says.
    uint32_t* hw = reinterpret_cast<uint32_t*>(item + g_off.hiddenWord);
    if (*hw & g_off.hiddenMask) {
      *hw &= ~g_off.hiddenMask;
      static int logs = 0;
      if (logs++ < 5) LOG_I("throw", "%s was hidden by the game: shown again", ue::ObjName(item).c_str());
    }
  }
  camera::FollowView(item);
}

// 8g (user: "make it the item thrown distance correlates to how hard you throw it"): the hand's fastest speed over the
// last 0.2 s (each over ~50 ms of its path), not its average - by the time the grip opens the arm is already slowing, so
// the average made every throw a lob. In the world (units/s), mapped now.
Vec3 ThrowVelocityOf(const Sample* samples, int count, int next) {
  if (count < 3) return {0, 0, 0};
  auto at = [&](int back) -> const Sample& { return samples[(next + kSamples * 2 - 1 - back) % kSamples]; };

  const double now = at(0).t;
  Vec3 best{0, 0, 0};
  double bestSpeed = 0;
  for (int i = 0; i < count - 1 && now - at(i).t < 0.2; ++i) {
    int j = i + 1;
    while (j < count - 1 && at(i).t - at(j).t < 0.05) ++j;
    const double dt = at(i).t - at(j).t;
    if (dt < 0.02 || dt > 0.12) continue;
    Vec3 a, b;
    if (!camera::TrackingToWorld(at(j).p, a) || !camera::TrackingToWorld(at(i).p, b)) continue;
    const Vec3 v = xrmath::Scale(xrmath::Sub(b, a), 1.0 / dt);
    const double s = xrmath::Length(v);
    if (s > bestSpeed) bestSpeed = s, best = v;
  }
  return best;
}
Vec3 ThrowVelocity() { return ThrowVelocityOf(g_samples, g_sampleCount, g_sampleNext); }

// 9c (user's clip: "Grabbing two throwable objects causes them to freak out and have it float around the player ... allow
// the player to be able to pick up two objects at the same time and throw them"): the game has one hand item, so a second
// pickup took the first one's place and both were fought over. A hand takes the pickup's own actor (the interaction's
// Owner) itself - out of physics, held at that hand - and letting go throws it the game's way for thrown things: falling
// physics (2, as the log shows them fly) with the hand's speed. 9c (user's clips: an empty hand's pickup "slides them
// towards it", and "allow the player to shoot a gun while holding a throwable in their off hand"): the game's pickup walked
// Sam to the item and took his hand item (no firing); loose things in the world (bottles, cans - EGameplayObjects, not
// inventory) are taken this way by any hand now (input.throw_own_pickups), so nothing moves him and his gun stays his.
struct Own {
  uintptr_t item = 0;
  uint8_t physicsWas = 0;
  bool collided = false;  // 9d: its collision as it was when taken (switched off while held).
  Sample samples[kSamples];
  int count = 0, next = 0;
} g_own[2];

void SetPhysics(uintptr_t a, uint8_t physics) {
  static const uintptr_t fn = ue::FindObject("SetPhysics", "Function", "Actor");
  if (fn) {
    alignas(8) uint8_t parms[32] = {};
    parms[0] = physics;
    camera::CallFunction(a, fn, parms);
  }
  if (g_off.physics >= 0) *reinterpret_cast<uint8_t*>(a + g_off.physics) = physics;
}

// 9d (user's clip: thrown things "seem to go through objects"): falling physics alone flew them through walls and props.
// The game's own throw for a gameplay object, EGameplayObject.Throw(Thrower, ThrowVelocity) (Echelon.u), puts it in its
// s_Flying state - hits walls and things, lands, makes its noise. False when it can't be called (then falling physics).
bool GameThrow(uintptr_t item, const Vec3& v) {
  static uintptr_t fn = 0, gameplayClass = 0;
  static int offThrower = -1, offVel = -1;
  static bool tried = false;
  if (!tried) {
    tried = true;
    fn = ue::FindObject("Throw", "Function", "EGameplayObject");
    gameplayClass = ue::FindObject("EGameplayObject", "Class");
    for (int i = 0, n = ue::ObjectCount(); fn && i < n; ++i) {
      const uintptr_t p = ue::ObjectAt(i);
      if (!p || ue::ObjOuter(p) != fn) continue;
      const std::string name = ue::ObjName(p);
      if (name == "Thrower") offThrower = ue::PropertyOffset(p);
      else if (name == "ThrowVelocity") offVel = ue::PropertyOffset(p);
    }
    LOG_I("throw", "the game's throw (EGameplayObject.Throw): %s, Thrower +%d, ThrowVelocity +%d", fn ? "found" : "MISSING", offThrower, offVel);
  }
  if (!fn || offVel < 0 || offVel > 48 || offThrower > 56 || !mod::Cfg()->GetBool("input.throw_own_game_throw", true)) return false;
  bool isA = false;
  int depth = 0;
  for (uintptr_t c = ue::ObjClass(item); c && depth < 32 && !isA; c = ue::Read<uintptr_t>(c + 0x28), ++depth) isA = c == gameplayClass;
  if (!isA) return false;
  const uintptr_t controller = camera::LastController();
  const uintptr_t sam = controller && ue::IsLive(controller) && g_off.pawn >= 0 ? ue::Read<uintptr_t>(controller + g_off.pawn) : 0;
  alignas(8) uint8_t parms[64] = {};
  if (offThrower >= 0) memcpy(parms + offThrower, &sam, sizeof sam);
  const float f[3] = {float(v.x), float(v.y), float(v.z)};
  memcpy(parms + offVel, f, sizeof f);
  return camera::CallFunction(item, fn, parms);
}

// 9g (user: "let me just pluck it off my chest ... give it the same physics throwable cans and bottles have"): a grenade or
// flare is thrown like a bottle - by its own Throw(Thrower, ThrowVelocity), the one its class (or the state it's in)
// gives it, found by name as the game's own call would (an override in the gadget's classes runs, not only
// EGameplayObject's). False when there's none to call.
bool GadgetThrow(uintptr_t item, const Vec3& v, const char*& which) {
  struct Fn {
    uintptr_t fn, outer;
    int thrower, vel;
  };
  static std::vector<Fn> fns;
  static bool listed = false;
  if (!listed) {
    listed = true;
    std::vector<uintptr_t> found;
    for (int i = 0, n = ue::ObjectCount(); i < n; ++i)
      if (const uintptr_t o = ue::ObjectAt(i); o && ue::ObjName(o) == "Throw" && ue::ObjName(ue::ObjClass(o)) == "Function") found.push_back(o);
    for (const uintptr_t f : found) fns.push_back({f, ue::ObjOuter(f), -1, -1});
    for (int i = 0, n = ue::ObjectCount(); i < n; ++i) {
      const uintptr_t p = ue::ObjectAt(i);
      if (!p) continue;
      for (Fn& f : fns)
        if (ue::ObjOuter(p) == f.fn) {
          const std::string name = ue::ObjName(p);
          if (name == "Thrower") f.thrower = ue::PropertyOffset(p);
          else if (name == "ThrowVelocity") f.vel = ue::PropertyOffset(p);
        }
    }
    std::string names;
    for (const Fn& f : fns) names += " " + ue::ObjName(f.outer) + "(" + std::to_string(f.thrower) + "," + std::to_string(f.vel) + ")";
    LOG_I("throw", "Throw functions in the game:%s", names.empty() ? " none" : names.c_str());
  }
  // The item's script state (UObject::StateFrame +0xC -> StateNode +0x1C, as for the controller's) first, then its classes.
  const uintptr_t frame = ue::Read<uintptr_t>(item + 0xC);
  const uintptr_t state = frame ? ue::Read<uintptr_t>(frame + 0x1C) : 0;
  const Fn* pick = nullptr;
  for (const Fn& f : fns)
    if (state && f.outer == state) pick = &f;
  int depth = 0;
  for (uintptr_t c = ue::ObjClass(item); !pick && c && depth < 32; c = ue::Read<uintptr_t>(c + 0x28), ++depth)
    for (const Fn& f : fns)
      if (f.outer == c) pick = &f;
  if (!pick || pick->vel < 0 || pick->vel > 48 || pick->thrower > 56) return false;
  static std::string named;
  named = ue::ObjName(pick->outer);
  which = named.c_str();
  const uintptr_t controller = camera::LastController();
  const uintptr_t sam = controller && ue::IsLive(controller) && g_off.pawn >= 0 ? ue::Read<uintptr_t>(controller + g_off.pawn) : 0;
  alignas(8) uint8_t parms[64] = {};
  if (pick->thrower >= 0) memcpy(parms + pick->thrower, &sam, sizeof sam);
  const float f[3] = {float(v.x), float(v.y), float(v.z)};
  memcpy(parms + pick->vel, f, sizeof f);
  return camera::CallFunction(item, pick->fn, parms);
}

void OwnTick(const bool grips[2]) {
  for (int k = 0; k < 2; ++k) {
    Own& o = g_own[k];
    if (!o.item) continue;
    if (!ue::IsLive(o.item)) {
      o = Own{};
      continue;
    }
    const xr::HeadPose& gp = xr::Hand(k).grip;
    if (grips[k] && gp.valid) {
      const InHand h = PlaceInHand(k);
      Place(o.item, xrmath::Mul(gp.orientation, h.q), Plus(gp.position, xrmath::Rotate(gp.orientation, h.t)));
      o.samples[o.next] = {Now(), gp.position};
      o.next = (o.next + 1) % kSamples, o.count = std::min(o.count + 1, kSamples);
      continue;
    }
    // Let go: thrown along the hand's motion at its fastest speed x input.throw_speed_scale (as the game's throws are).
    const Vec3 v = xrmath::Scale(ThrowVelocityOf(o.samples, o.count, o.next), mod::Cfg()->GetFloat("input.throw_speed_scale", 2.2));
    camera::Unfollow(o.item);
    if (o.collided) SetActorCollision(o.item, true);  // 9d: back in the collision hash, where it is now.
    SetPhysics(o.item, 2);  // (Its Throw expects a thing in the air; and the fallback.)
    if (g_off.velocity >= 0) WriteVec(o.item, g_off.velocity, v);
    const bool game = GameThrow(o.item, v);
    if (game && g_off.velocity >= 0 && xrmath::Length(ReadVec(o.item, g_off.velocity)) < 1) WriteVec(o.item, g_off.velocity, v);
    xr::Pulse(k, 0.5f, 0.06f);
    LOG_I("throw", "%s thrown from the %s hand at %.0f units/s (held by the hand itself; %s)", ue::ObjName(o.item).c_str(), k == input::kLeft ? "left" : "right",
          xrmath::Length(v), game ? "the game's throw" : "falling physics only");
    o = Own{};
  }
}

// A loose thing in the world (not an inventory item): an EGameplayObject, or a bottle / can by its class.
bool WorldThrowable(uintptr_t item) {
  const std::string c = ue::ObjName(ue::ObjClass(item));
  std::string l = c;
  for (char& ch : l) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  return c == "EGameplayObject" || l.find("bottle") != std::string::npos || l.find("can") == 1 || l.find("ecan") == 0;
}

}  // namespace

void NotePickup(int hand) {
  g_expectHand = hand, g_expectAt = GetTickCount();
}

bool TakeSecond(int hand, uintptr_t interaction) {
  Resolve();
  if (hand < 0 || hand > 1 || g_own[hand].item || g_off.location < 0) return false;
  auto cfg = mod::Cfg();
  static const int offOwner = ue::OffsetOf("Actor", "Owner");
  const uintptr_t item = offOwner >= 0 ? ue::Read<uintptr_t>(interaction + offOwner) : 0;
  if (!item || !ue::IsLive(item) || item == g_item || item == g_own[1 - hand].item) return false;
  const bool otherHas = (g_item && g_hand != hand) || (g_expectHand >= 0 && g_expectHand != hand);
  const bool second = otherHas && cfg->GetBool("input.throw_two_items", true);
  const bool own = WorldThrowable(item) && cfg->GetBool("input.throw_own_pickups", true);
  if (!second && !own) return false;  // An inventory item: the game's own pickup.
  Own& o = g_own[hand];
  o = Own{};
  o.item = item;
  o.physicsWas = g_off.physics >= 0 ? ue::Read<uint8_t>(item + g_off.physics) : 0;
  SetPhysics(item, 0);  // Held: no falling.
  // 9d: out of the collision hash while the hand holds it (the engine's switch), back as it was when it's thrown.
  o.collided = ActorCollides(item);
  if (o.collided) SetActorCollision(item, false);
  LOG_I("throw", "%s hand takes %s itself (%s)%s", hand == input::kLeft ? "left" : "right", ue::ObjName(item).c_str(), ue::ObjName(ue::ObjClass(item)).c_str(),
        second ? " - the other hand already holds one" : " - no walk to it, the gun stays his");
  return true;
}

// --- 9b: gadgets (user: "lets work on the gameplay features that aren't available yet like the frag grenades in the assault
// loadouts or whatever throwable objects sam has in the stealth or remmington loadouts"). Sam's grenades and flares are
// inventory items (EPawn.FullInventory -> EInventory.InventoryList, each with its Quantity). A free hand's grip at the
// gadget pouch on his belt (weapons::GadgetBelt) has the game put one in his hand (EPlayerController.ChangeHandObject, as
// for the guns) - the kind last used, else the first he has - and from then on it's held and thrown like a picked-up
// bottle (the game's own throw, from the hand at its speed). One picked in the game's own item menu (the watch) is taken
// by a free hand the same way: grip to hold it, let go to throw.
namespace {
const char* const kThrowables[] = {"EFragGrenade", "EFlashGrenade", "ESmokeGrenade", "EChemicalFlare", "EFlare"};
constexpr int kThrowableKinds = 5;
int ThrowableKind(uintptr_t item) {
  if (!item) return -1;
  const std::string c = ue::ObjName(ue::ObjClass(item));
  for (int i = 0; i < kThrowableKinds; ++i)
    if (c == kThrowables[i]) return i;
  return -1;
}
struct GadgetOffsets {
  bool tried = false;
  int inventory = -1, list = -1, quantity = -1, objParm = -1;
  uintptr_t change = 0;
} g_gad;
int g_beltHand = -1;   // A hand that just reached into the pouch (its grip is the gadget's while the game hands it over).
uintptr_t g_thrownItem = 0;  // 9g: the gadget last thrown by its own Throw (not taken off the chest while it flies).
DWORD g_thrownAt = 0;
int g_lastKind = -1;   // The kind used last (taken again first).
std::atomic<int> g_kinds{0};  // Kinds he carries now (the pouch is drawn while there are any).
void ResolveGadgets() {
  if (g_gad.tried) return;
  g_gad.tried = true;
  g_gad.inventory = ue::OffsetOf("EPawn", "FullInventory");
  g_gad.list = ue::OffsetOf("EInventory", "InventoryList");
  g_gad.quantity = ue::OffsetOf("EInventoryItem", "Quantity");
  g_gad.change = ue::FindObject("ChangeHandObject", "Function", "EPlayerController");
  for (int i = 0, n = g_gad.change ? ue::ObjectCount() : 0; i < n && g_gad.objParm < 0; ++i) {
    const uintptr_t o = ue::ObjectAt(i);
    if (o && ue::ObjOuter(o) == g_gad.change && ue::ObjName(o) == "Obj") g_gad.objParm = ue::PropertyOffset(o);
  }
  LOG_I("throw", "gadgets: FullInventory +%d, InventoryList +%d, Quantity +%d, ChangeHandObject %s (Obj +%d)", g_gad.inventory, g_gad.list,
        g_gad.quantity, g_gad.change ? "ok" : "MISSING", g_gad.objParm);
}
// Each kind he carries (Quantity > 0): its item, else 0. Returns how many kinds.
int Throwables(uintptr_t pawn, uintptr_t items[kThrowableKinds]) {
  for (int i = 0; i < kThrowableKinds; ++i) items[i] = 0;
  if (g_gad.inventory < 0 || g_gad.list < 0) return 0;
  const uintptr_t inv = ue::Read<uintptr_t>(pawn + g_gad.inventory);
  if (!inv) return 0;
  const uintptr_t data = ue::Read<uintptr_t>(inv + g_gad.list);
  const int32_t num = ue::Read<int32_t>(inv + g_gad.list + 4);
  int kinds = 0;
  for (int i = 0; data && i < num && i < 128; ++i) {
    const uintptr_t it = ue::Read<uintptr_t>(data + i * 4);
    const int k = ThrowableKind(it);
    if (k < 0 || items[k]) continue;
    if (g_gad.quantity >= 0 && ue::Read<int32_t>(it + g_gad.quantity) <= 0) continue;
    items[k] = it, ++kinds;
  }
  return kinds;
}
}  // namespace

int GadgetKinds() { return g_kinds.load(); }
bool Holding(int hand) { return (g_item && hand == g_hand) || hand == g_beltHand || (hand >= 0 && hand < 2 && g_own[hand].item); }
bool PickupPending() { return g_expectHand >= 0; }
// 9b (the log: "EbottleWhisky5 let go ... the game's throw set off", the gun raised on the same tick, then "the game didn't
// throw"): a pickup coming, an item held, a throw under way and the 1.5 s after it - the game's hands are busy.
bool Busy() {
  static DWORD flightSeen = 0;
  if (g_flight.item) flightSeen = GetTickCount();
  return g_expectHand >= 0 || g_item || g_flight.item || (flightSeen && GetTickCount() - flightSeen < 1500);
}
bool Adjusting() { return g_freeze.on; }

void OnPlayerTick(uintptr_t controller, const bool grips[2], bool adjustHeld, bool adjustTap) {
  auto cfg = mod::Cfg();
  if (!cfg->GetBool("input.throw_by_hand", true)) {
    g_item = 0, g_hand = -1, g_freeze = {};
    return;
  }
  Resolve();
  if (g_off.pawn < 0 || g_off.handItem < 0 || g_off.location < 0 || g_off.rotation < 0) return;
  const uintptr_t pawn = ue::Read<uintptr_t>(controller + g_off.pawn);
  if (!pawn) return;
  const uintptr_t handItem = ue::Read<uintptr_t>(pawn + g_off.handItem);
  OwnTick(grips);  // 9c: items the hands hold themselves (held / thrown).

  // 9b: the gadget pouch - a free hand's grip there takes out a grenade or flare.
  ResolveGadgets();
  uintptr_t gadgets[kThrowableKinds];
  {
    static DWORD counted = 0;
    if (GetTickCount() - counted > 1000) counted = GetTickCount(), g_kinds = Throwables(pawn, gadgets);
  }
  static bool gripWas[2] = {false, false};
  for (int k = 0; k < 2; ++k) {
    const bool pressed = grips[k] && !gripWas[k];
    gripWas[k] = grips[k];
    if (!pressed || !cfg->GetBool("input.gadget_belt", true) || g_item || g_expectHand >= 0 || g_beltHand >= 0 || g_flight.item) continue;
    if (weapons::Held(k) != weapons::kNone || weapons::Holding(k) || weapons::WantsMagazine(k)) continue;  // (A reload's magazine first.)
    const xr::HeadPose& gp = xr::Hand(k).grip;
    if (!gp.valid) continue;
    // 9b (user: "Make sams throwable equipment a grabbable on the left breast"): by default the left breast - the knife's
    // right-breast spot mirrored (head frame: x right, y up, -z forward), either free hand; input.gadget_spot "belt" keeps
    // the belt pouch.
    if (cfg->GetEnum("input.gadget_spot", "chest") == "belt") {
      Vec3 belt;
      if (!weapons::GadgetBelt(belt) || xrmath::Length(xrmath::Sub(gp.position, belt)) > cfg->GetFloat("input.gadget_reach_m", 0.14)) continue;
    } else {
      const xr::HeadPose& head = xr::Head();
      if (!head.valid) continue;
      const Vec3 r = gestures::HeadRelative(head.orientation, head.position, gp.position);
      const auto atLeftBreast = [](const Vec3& v) { return v.x < -0.02 && v.x > -0.30 && v.y > -0.55 && v.y < -0.15 && v.z > -0.28 && v.z < 0.14; };
      // 9g (user: "I'm not able to pull the flash bang off my chest"): the head frame moves the spot with the head - looking
      // down at the chest swung it forward, away from the chest. The same spot in the head's level frame (its yaw only)
      // counts too.
      const Vec3 f = xrmath::Rotate(head.orientation, Vec3{0, 0, -1});
      const double yawDeg = std::atan2(-f.x, -f.z) * 180.0 / 3.14159265358979;
      const Vec3 lv = xrmath::Rotate(xrmath::Conjugate(AxisQuat({0, 1, 0}, yawDeg)), xrmath::Sub(gp.position, head.position));
      if (!atLeftBreast(r) && !atLeftBreast(lv)) {
        if (lv.y < -0.05 && lv.y > -0.75 && lv.x > -0.45 && lv.x < 0.0 && lv.z > -0.45 && lv.z < 0.3)  // Near it: why not.
          LOG_I("throw", "%s grip near the gadget spot but outside it: head frame (%.2f, %.2f, %.2f), level (%.2f, %.2f, %.2f) m",
                k == input::kLeft ? "left" : "right", r.x, r.y, r.z, lv.x, lv.y, lv.z);
        continue;
      }
    }
    if (!Throwables(pawn, gadgets)) {
      xr::Pulse(k, 0.15f, 0.03f);
      LOG_I("throw", "%s hand reached for a gadget: no grenades or flares on him", k == input::kLeft ? "left" : "right");
      continue;
    }
    int kind = g_lastKind >= 0 && gadgets[g_lastKind] ? g_lastKind : -1;
    for (int i = 0; kind < 0 && i < kThrowableKinds; ++i)
      if (gadgets[i]) kind = i;
    const uintptr_t item = gadgets[kind];
    g_lastKind = kind;
    if (item == g_thrownItem && GetTickCount() - g_thrownAt < 5000) {  // 9g: that one's still in the air (or just landed).
      xr::Pulse(k, 0.15f, 0.03f);
      LOG_I("throw", "%s hand reached for a gadget: %s was just thrown (its next one isn't ready)", k == input::kLeft ? "left" : "right",
            ue::ObjName(item).c_str());
      continue;
    }
    xr::Pulse(k, 0.5f, 0.05f);
    if (handItem == item) {  // Already in his hand (the game kept the next one there): this hand holds it.
      g_item = item, g_hand = k, g_detached = false, g_gripWas = false, g_sampleCount = 0, g_freeze = {};
      LOG_I("throw", "%s hand takes %s (already in his hand)", k == input::kLeft ? "left" : "right", ue::ObjName(item).c_str());
      continue;
    }
    if (!g_gad.change || g_gad.objParm < 0) continue;
    alignas(8) uint8_t parms[32] = {};
    *reinterpret_cast<uintptr_t*>(parms + g_gad.objParm) = item;
    camera::CallFunction(controller, g_gad.change, parms);
    g_lastItem = handItem, g_expectHand = k, g_expectAt = GetTickCount(), g_beltHand = k;
    LOG_I("throw", "%s hand takes %s (%d left)", k == input::kLeft ? "left" : "right", ue::ObjName(item).c_str(),
          g_gad.quantity >= 0 ? ue::Read<int32_t>(item + g_gad.quantity) : -1);
  }

  // A pickup just taken: the hand item that turns up in the next 4 s is the one this hand holds.
  if (g_expectHand < 0) g_beltHand = -1;
  if (g_expectHand >= 0) {
    if (GetTickCount() - g_expectAt > 4000) {
      LOG_I("throw", g_beltHand >= 0 ? "the game didn't put the gadget in his hand" : "the pickup didn't turn into a hand item");
      g_expectHand = -1, g_beltHand = -1;
    } else if (handItem && handItem == g_item) {
      // 8h (the log: "right hand holds" / "left hand holds" the same bottle every tick): a hand reaching for the pickup
      // already held took it over each tick - the jitter. The held item stays with its hand.
      g_expectHand = -1;
    } else if (handItem && handItem != g_lastItem && ue::IsLive(handItem)) {
      g_item = handItem, g_hand = g_expectHand, g_detached = false, g_gripWas = false, g_sampleCount = 0, g_freeze = {};  // Held once its grip closes.
      g_expectHand = -1;
      LOG_I("throw", "%s hand holds %s (%s)", g_hand == input::kLeft ? "left" : "right", ue::ObjName(g_item).c_str(), ue::ObjName(ue::ObjClass(g_item)).c_str());
    }
  }
  // 9b: a grenade or flare picked in the game's own item menu: a free hand (the off hand first) takes it - grip to hold it,
  // let go to throw.
  if (!g_item && g_expectHand < 0 && !g_flight.item && handItem && handItem != g_lastItem && cfg->GetBool("input.gadget_belt", true)) {
    if (const int kind = ThrowableKind(handItem); kind >= 0) {
      const int dom = cfg->GetEnum("input.dominant_hand", "right") == "left" ? input::kLeft : input::kRight;
      int hand = -1;
      for (const int k : {1 - dom, dom})
        if (hand < 0 && weapons::Held(k) == weapons::kNone && !weapons::Holding(k)) hand = k;
      if (hand >= 0) {
        g_item = handItem, g_hand = hand, g_detached = false, g_gripWas = false, g_sampleCount = 0, g_freeze = {};
        g_lastKind = kind;
        LOG_I("throw", "%s picked in the game's menu: the %s hand takes it (grip to hold, let go to throw)", ue::ObjName(handItem).c_str(),
              hand == input::kLeft ? "left" : "right");
      }
    }
  }
  if (g_expectHand < 0 && !g_item) g_lastItem = handItem;

  if (g_trace.item && g_trace.after >= 0) TraceTick("flying");
  // A throw set off: the game's view pinned along it until the item flies; then it starts at the hand with its speed.
  if (g_flight.item) {
    TraceTick("waiting for the game");
    // 8h (user: "sometimes it'll move the camera"): the controller's turn is the view's, so the throw's aim turned the view
    // (for as long as 1.5 s when the game didn't throw). The yaw change is taken out of the view while it's held, and the
    // controller's own turn goes back when the item flies or the wait ends.
    auto restore = [&] {
      memcpy(reinterpret_cast<void*>(controller + g_off.rotation), g_flight.viewWas, 12);
      g_heldYaw = g_flight.viewWas[1], g_holdUntil = GetTickCount() + 300;  // 8p: the game's camera may take a tick to come back.
    };
    const DWORD waited = GetTickCount() - g_flight.since;
    if (!ue::IsLive(g_flight.item) || waited > (g_flight.gadget ? 1500u : 1000u)) {
      LOG_I("throw", "the game didn't throw %s (no flight within %.1f s)", ue::IsLive(g_flight.item) ? ue::ObjName(g_flight.item).c_str() : "-",
            g_flight.gadget ? 1.5 : 1.0);
      restore();
      // 9g (user: "when I threw it the thing froze in air and wouldn't move at all"): a gadget the game didn't throw was left
      // where the hand let go of it. It's still his hand item: back to the hand that held it (grip to hold it again).
      const uintptr_t was = g_flight.item;
      const int hand = g_flight.hand;
      g_flight = {};
      if (hand >= 0 && ue::IsLive(was) && handItem == was && !g_item) {
        g_item = was, g_hand = hand, g_detached = false, g_gripWas = false, g_sampleCount = 0, g_freeze = {};
        xr::Pulse(hand, 0.3f, 0.05f);
        LOG_I("throw", "%s back to the %s hand (grip to hold it again)", ue::ObjName(was).c_str(), hand == input::kLeft ? "left" : "right");
      }
    } else {
      if (g_flight.gadget && !g_flight.altTried && waited > 350 &&
          (g_off.physics < 0 || ue::Read<uint8_t>(g_flight.item + g_off.physics) == g_flight.physicsWas)) {
        // 9g (the log: Fire with a flashbang in hand - no throw, no state change, twice): the game's own hints throw gadgets
        // with its secondary fire. So AltFire once, when Fire hasn't thrown it within 0.35 s.
        g_flight.altTried = true;
        buttons::Tap("alt_fire");
        LOG_I("throw", "%s: Fire didn't throw it - AltFire tried", ue::ObjName(g_flight.item).c_str());
      }
      memcpy(reinterpret_cast<void*>(controller + g_off.rotation), g_flight.aim, 12);
      const uint8_t phys = g_off.physics >= 0 ? ue::Read<uint8_t>(g_flight.item + g_off.physics) : 0;
      if (phys != g_flight.physicsWas && phys != 0) {
        // 8i: through the engine too (written into Location only, it's drawn where the game last put it - Sam's hand).
        camera::Unfollow(g_flight.item);
        if (g_off.setLocation) {
          struct {
            float loc[3];
            uint32_t noCheck, ret;
          } lp{{float(g_flight.from.x), float(g_flight.from.y), float(g_flight.from.z)}, 1, 0};
          camera::CallFunction(g_flight.item, g_off.setLocation, &lp);
        }
        if (!ActorCollides(g_flight.item)) WriteVec(g_flight.item, g_off.location, g_flight.from);  // 9d (see ActorCollides).
        if (g_off.velocity >= 0) WriteVec(g_flight.item, g_off.velocity, g_flight.vel);
        LOG_I("throw", "%s flies (physics %u): from the hand at %.0f units/s", ue::ObjName(g_flight.item).c_str(), phys, xrmath::Length(g_flight.vel));
        if (g_trace.item) g_trace.after = 0;
        restore();
        g_flight = {};
      } else {
        // 8i (user: "a jitter when I let go of the thrown object"): until the game lets go of it, it went back to Sam's
        // hidden hand (gone, then back at the hand, then flying). It stays where the hand let go of it.
        const bool attached = g_off.base >= 0 && ue::Read<uintptr_t>(g_flight.item + g_off.base) != 0;
        if (attached && g_off.detach) {
          struct {
            uintptr_t attachment;
            uint32_t ret;
          } p{g_flight.item, 0};
          camera::CallFunction(pawn, g_off.detach, &p);
        }
        Place(g_flight.item, g_flight.q, g_flight.t);
      }
    }
  }

  if (!g_item) return;
  if (!ue::IsLive(g_item) || handItem != g_item) {  // Used, put away or swapped by the game.
    LOG_I("throw", "the hand item changed: no longer held");
    g_item = 0, g_hand = -1, g_freeze = {};
    return;
  }
  // 9g (user: "when I selected it it floated around me and I was only able to grab it with my left hand"): one picked in the
  // game's menu went to the off hand, and until that hand gripped it the game kept it on Sam's hidden hand (floating about).
  // Until it's first held, either free hand's grip takes it, and it sits in the hand it went to meanwhile.
  const bool neverHeld = !g_gripWas && g_sampleCount == 0;
  if (neverHeld && !grips[g_hand]) {
    const int other = 1 - g_hand;
    if (grips[other] && weapons::Held(other) == weapons::kNone && !weapons::Holding(other) && !g_own[other].item) {
      g_hand = other;
      LOG_I("throw", "%s: the %s hand takes it", ue::ObjName(g_item).c_str(), other == input::kLeft ? "left" : "right");
    }
  }
  const bool grip = grips[g_hand];
  const xr::HeadPose& gp = xr::Hand(g_hand).grip;
  if (neverHeld && !grip && gp.valid && !g_freeze.on) {
    const bool attached = g_off.base >= 0 && ue::Read<uintptr_t>(g_item + g_off.base) != 0;
    if ((!g_detached || attached) && g_off.detach) {
      struct {
        uintptr_t attachment;
        uint32_t ret;
      } p{g_item, 0};
      camera::CallFunction(pawn, g_off.detach, &p);
      g_detached = true;
    }
    const InHand h = PlaceInHand(g_hand);
    g_itemQ = xrmath::Mul(gp.orientation, h.q), g_itemT = Plus(gp.position, xrmath::Rotate(gp.orientation, h.t));
    Place(g_item, g_itemQ, g_itemT);
  }
  if (grip && gp.valid) {
    // 8f: the game can put it back on Sam's animated hand (its Base set again), so it jumped between his hand and
    // yours - taken off again whenever that happens.
    const bool reattached = g_off.base >= 0 && ue::Read<uintptr_t>(g_item + g_off.base) != 0;
    if ((!g_detached || reattached) && g_off.detach) {
      struct {
        uintptr_t attachment;
        uint32_t ret;
      } p{g_item, 0};
      camera::CallFunction(pawn, g_off.detach, &p);
      static int again = 0;
      if (g_detached && again++ < 5) LOG_I("throw", "%s was put back on Sam's hand by the game: taken off again", ue::ObjName(g_item).c_str());
      g_detached = true;
    }
    // 8g: the grip adjustment (see InHand).
    if (g_freeze.on && adjustTap) {
      InHand h;
      h.q = xrmath::Mul(xrmath::Conjugate(gp.orientation), g_freeze.q);
      h.t = xrmath::Rotate(xrmath::Conjugate(gp.orientation), xrmath::Sub(g_freeze.t, gp.position));
      g_saved[g_hand] = h, g_haveSaved[g_hand] = true;
      const std::string key = AdjustKey(g_hand);
      auto put = [&](const char* name, double v) {
        char buf[32];
        snprintf(buf, sizeof buf, "%.4f", v);
        debugmenu::SetUserSetting(key + name, buf);
      };
      put("x", h.t.x * 100), put("y", h.t.y * 100), put("z", h.t.z * 100), put("qx", h.q.x), put("qy", h.q.y), put("qz", h.q.z), put("qw", h.q.w);
      put("saved", 1);
      g_freeze = {};
      xr::Pulse(g_hand, 0.8f, 0.12f);
      LOG_I("throw", "held item placement saved for the %s hand: (%.1f, %.1f, %.1f) cm", g_hand == input::kLeft ? "left" : "right", h.t.x * 100, h.t.y * 100, h.t.z * 100);
    } else if (!g_freeze.on && adjustHeld) {
      g_freeze = {true, g_itemQ, g_itemT};
      xr::Pulse(g_hand, 0.5f, 0.3f);
      LOG_I("throw", "held item adjustment: it's held still - move your hand to hold it, then tap X to save");
    }
    if (g_freeze.on) {
      Place(g_item, g_freeze.q, g_freeze.t);
    } else {
      const InHand h = PlaceInHand(g_hand);
      g_itemQ = xrmath::Mul(gp.orientation, h.q), g_itemT = Plus(gp.position, xrmath::Rotate(gp.orientation, h.t));
      Place(g_item, g_itemQ, g_itemT);
    }
    g_samples[g_sampleNext] = {Now(), gp.position};
    g_sampleNext = (g_sampleNext + 1) % kSamples, g_sampleCount = std::min(g_sampleCount + 1, kSamples);
  } else if (g_gripWas && !grip && g_freeze.on) {
    // Let go while adjusting: cancelled, the item stays the hand's (grip again to hold it).
    g_freeze = {};
    LOG_I("throw", "held item adjustment cancelled (the grip opened)");
  } else if (g_gripWas && !grip) {
    // Let go: the game's throw, along the hand's motion (or straight ahead when it barely moved), at the hand's fastest
    // speed x input.throw_speed_scale (a real arm in a headset throws slower than the game's throws fly).
    const Vec3 v = xrmath::Scale(ThrowVelocity(), cfg->GetFloat("input.throw_speed_scale", 2.2));
    const double speed = xrmath::Length(v);
    const Vec3 dir = speed > 1 ? xrmath::Scale(v, 1.0 / speed) : Vec3{0, 0, -1};
    // 9g (user: "give it the same physics throwable cans and bottles have"): a grenade or flare flies by its own Throw from
    // the hand, as a bottle does - no Fire, no wait on Sam's throwing animation. (Fire/AltFire below if it has none.)
    if (ThrowableKind(g_item) >= 0 && cfg->GetBool("input.gadget_own_throw", true)) {
      const uintptr_t item = g_item;
      const int32_t qWas = g_gad.quantity >= 0 ? ue::Read<int32_t>(item + g_gad.quantity) : -1;
      const bool attached = g_off.base >= 0 && ue::Read<uintptr_t>(item + g_off.base) != 0;
      if (attached && g_off.detach) {
        struct {
          uintptr_t attachment;
          uint32_t ret;
        } p{item, 0};
        camera::CallFunction(pawn, g_off.detach, &p);
      }
      camera::Unfollow(item);
      const bool collided = ActorCollides(item);
      const uint8_t physWas = g_off.physics >= 0 ? ue::Read<uint8_t>(item + g_off.physics) : 0;
      if (!collided) SetActorCollision(item, true);  // Hits walls and the floor in flight (the engine's own switch).
      SetPhysics(item, 2);
      if (g_off.velocity >= 0) WriteVec(item, g_off.velocity, v);
      const char* which = "";
      if (GadgetThrow(item, v, which)) {
        if (g_off.velocity >= 0 && xrmath::Length(ReadVec(item, g_off.velocity)) < 1) WriteVec(item, g_off.velocity, v);
        g_trace = {item}, g_trace.after = 0;  // Its first ticks of flight logged.
        xr::Pulse(g_hand, 0.5f, 0.06f);
        LOG_I("throw", "%s thrown from the %s hand at %.0f units/s by %s.Throw (collision was %s; quantity %d -> %d, hand item now %s)",
              ue::ObjName(item).c_str(), g_hand == input::kLeft ? "left" : "right", speed, which, collided ? "on" : "off", qWas,
              g_gad.quantity >= 0 ? ue::Read<int32_t>(item + g_gad.quantity) : -1,
              ue::Read<uintptr_t>(pawn + g_off.handItem) ? ue::ObjName(ue::Read<uintptr_t>(pawn + g_off.handItem)).c_str() : "none");
        g_lastItem = item;  // Not taken again as a new hand item while it's still his.
        g_thrownItem = item, g_thrownAt = GetTickCount();
        g_item = 0, g_hand = -1;
        g_gripWas = grip;
        return;
      }
      LOG_I("throw", "%s has no Throw of its own to call: the game's Fire instead", ue::ObjName(item).c_str());
      SetPhysics(item, physWas);
      if (!collided) SetActorCollision(item, false);
    }
    g_flight = {};
    g_flight.item = g_item, g_flight.since = GetTickCount(), g_flight.vel = v;
    g_flight.hand = g_hand, g_flight.gadget = ThrowableKind(g_item) >= 0;
    g_trace = {g_item};
    g_flight.from = ReadVec(g_item, g_off.location);
    g_flight.q = g_itemQ, g_flight.t = g_itemT;
    g_flight.physicsWas = g_off.physics >= 0 ? ue::Read<uint8_t>(g_item + g_off.physics) : 0;
    g_flight.aim[0] = xrmath::ToUnits(std::atan2(dir.z, std::hypot(dir.x, dir.y))), g_flight.aim[1] = xrmath::ToUnits(std::atan2(dir.y, dir.x));
    memcpy(g_flight.viewWas, reinterpret_cast<const void*>(controller + g_off.rotation), 12);
    g_flight.aim[2] = g_flight.viewWas[2];
    g_flight.viewTurn = static_cast<int16_t>(static_cast<uint16_t>(g_flight.aim[1] - g_flight.viewWas[1]));
    // 8p (user: "a little flicker when letting go"): the view was kept by TurnView, which lands at once while the game's
    // camera follows the controller a tick later - a frame looked along the throw (night vision's afterglow kept it ~1 s).
    // Now the view's yaw is held at viewWas (HeldViewYaw, camera_hook) until the throw is over.
    buttons::Tap("fire");
    xr::Pulse(g_hand, 0.5f, 0.06f);
    LOG_I("throw", "%s let go at %.0f units/s: the game's throw set off", ue::ObjName(g_item).c_str(), speed);
    g_item = 0, g_hand = -1;
  }
  g_gripWas = grip;
}

}  // namespace scctvr::throwing

namespace scctvr::throwing {
bool CaptureFrame(int hand, Quat& baseQ, Vec3& baseT, Quat& adjQ, Vec3& adjT, std::string& keys, std::string& name,
                  std::vector<uintptr_t>& actors) {
  if (hand < 0 || hand > 1 || hand != g_hand || !g_item || !ue::IsLive(g_item)) return false;
  const xr::HeadPose& gp = xr::Hand(hand).grip;
  if (!gp.valid) return false;
  baseQ = gp.orientation, baseT = gp.position;
  const InHand h = PlaceInHand(hand);
  adjQ = h.q, adjT = h.t;
  keys = AdjustKey(hand);
  name = ue::ObjName(ue::ObjClass(g_item));
  actors = {g_item};
  return true;
}
}  // namespace scctvr::throwing

namespace scctvr::throwing {
// 8k (user: "the flicker ... look closely to when I throw it"; the trace: the tick after the let-go the item was at Sam's
// hidden hand, 60-90 units from yours, then at yours flying): the game's throw puts it back on Sam's hand during its own
// tick, after the mod's, and that frame was drawn there. Right before each Draw (the world has ticked) a throw waiting on
// the game keeps the item where the hand let go of it, and one the game has just set off starts there.
void BeforeDraw() {
  if (!g_flight.item || !ue::IsLive(g_flight.item) || g_off.location < 0) return;
  const uint8_t phys = g_off.physics >= 0 ? ue::Read<uint8_t>(g_flight.item + g_off.physics) : 0;
  if (phys != g_flight.physicsWas && phys != 0) {
    if (g_off.setLocation) {
      struct {
        float loc[3];
        uint32_t noCheck, ret;
      } lp{{float(g_flight.from.x), float(g_flight.from.y), float(g_flight.from.z)}, 1, 0};
      camera::CallFunction(g_flight.item, g_off.setLocation, &lp);
    }
    if (!ActorCollides(g_flight.item)) WriteVec(g_flight.item, g_off.location, g_flight.from);  // 9d (see ActorCollides).
  } else {
    Place(g_flight.item, g_flight.q, g_flight.t);
  }
}
}  // namespace scctvr::throwing

namespace scctvr::throwing {
// 8p: while a throw waits on the game (the controller turned along it), and a moment after, the view's yaw to use.
bool HeldViewYaw(int32_t& yaw) {
  if (g_flight.item) return yaw = g_flight.viewWas[1], true;
  if (g_holdUntil && GetTickCount() < g_holdUntil) return yaw = g_heldYaw, true;
  g_holdUntil = 0;
  return false;
}
}  // namespace scctvr::throwing

namespace scctvr::throwing {
namespace {
struct ColFns {
  bool tried = false;
  uintptr_t setCollision = 0;
  int arg = -1, word = -1;
  uint32_t mask = 0;
} g_col;
void ResolveCol() {
  if (g_col.tried) return;
  g_col.tried = true;
  g_col.setCollision = ue::FindObject("SetCollision", "Function", "Actor");
  for (int i = 0, n = ue::ObjectCount(); g_col.setCollision && i < n; ++i)
    if (const uintptr_t p = ue::ObjectAt(i); p && ue::ObjOuter(p) == g_col.setCollision && ue::ObjName(p) == "NewUseCollision")
      g_col.arg = ue::PropertyOffset(p);
  if (const uintptr_t prop = ue::FindProperty("Actor", "bUseCollision"))
    g_col.word = ue::PropertyOffset(prop), g_col.mask = ue::Read<uint32_t>(prop + ue::GetLayout().propOffset + 0x10);
  LOG_I("throw", "collision switch: SetCollision %s (NewUseCollision +%d), Actor.bUseCollision +%d/%X", g_col.setCollision ? "ok" : "MISSING", g_col.arg,
        g_col.word, g_col.mask);
}
}  // namespace

bool ActorCollides(uintptr_t actor) {
  ResolveCol();
  if (!actor || g_col.word < 0 || !g_col.mask) return true;  // Unknown: treated as in the hash (never written directly).
  return (ue::Read<uint32_t>(actor + g_col.word) & g_col.mask) != 0;
}

bool SetActorCollision(uintptr_t actor, bool on) {
  ResolveCol();
  if (!actor || !ue::IsLive(actor) || !g_col.setCollision || g_col.arg < 0 || g_col.arg > 56) return false;
  alignas(8) uint8_t parms[64] = {};
  const uint32_t v = on ? 1u : 0u;
  memcpy(parms + g_col.arg, &v, sizeof v);
  return camera::CallFunction(actor, g_col.setCollision, parms);
}
}  // namespace scctvr::throwing

namespace scctvr::throwing {
// 9d (user's clip: "when holding an item in one hand they still have the interactable logo and you can pull it out of that
// hand with the other hand"): the game still offers the pickup of a thing a hand holds itself (its interaction stays on it).
bool HeldByHand(uintptr_t interaction) {
  static const int offOwner = ue::OffsetOf("Actor", "Owner");
  const uintptr_t item = interaction && offOwner >= 0 ? ue::Read<uintptr_t>(interaction + offOwner) : 0;
  return item && (item == g_own[0].item || item == g_own[1].item || item == g_item);
}
}  // namespace scctvr::throwing
