#include "weapons/weapons.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/mod.h"
#include "comfort/comfort.h"
#include "core/ue_reflect.h"
#include "debug/debug_menu.h"
#include "diagnostics/mesh_capture.h"
#include "diagnostics/log.h"
#include "input/buttons.h"
#include "input/xr_session.h"
#include "interact/bodies.h"
#include "interact/grab_takedown.h"
#include "interact/model_capture.h"
#include "interact/throwing.h"
#include "body/sam_hands.h"
#include "render/gun_models.h"
#include "ui/wrist.h"

namespace scctvr::camera {
bool TrackingToWorld(const xrmath::Vec3& xrPos, xrmath::Vec3& world);
bool WorldToTracking(const xrmath::Vec3& world, xrmath::Vec3& xrPos);
bool CallFunction(uintptr_t object, uintptr_t function, void* parms);
void FollowView(uintptr_t actor);  // 7z: a held item follows the view's mapping until the next tick.
}  // namespace scctvr::camera

namespace scctvr::weapons {
namespace {

using mesh::Add;
using mesh::Mul;
using xrmath::Quat;
using xrmath::Vec3;

std::atomic<int> g_held[2] = {kNone, kNone};
std::atomic<int> g_support{-1};  // The hand holding the SC-20K's front module, or -1.
DWORD g_lowerUntil = 0;  // 8b: the game's aim kept down until then (an interaction with the other hand).
std::atomic<int> g_ammoShown[3][2] = {{-1, -1}, {-1, -1}, {-1, -1}};  // 7c: by Gun, {magazine, spares}, for the counter.
bool g_gripWas[2] = {false, false};

// A rotation from its axes (the columns of its matrix).
Quat FromBasis(const Vec3& x, const Vec3& y, const Vec3& z) {
  const double tr = x.x + y.y + z.z;
  Quat q;
  if (tr > 0) {
    const double s = std::sqrt(tr + 1.0) * 2;
    q = {(y.z - z.y) / s, (z.x - x.z) / s, (x.y - y.x) / s, 0.25 * s};
  } else if (x.x > y.y && x.x > z.z) {
    const double s = std::sqrt(1.0 + x.x - y.y - z.z) * 2;
    q = {0.25 * s, (y.x + x.y) / s, (z.x + x.z) / s, (y.z - z.y) / s};
  } else if (y.y > z.z) {
    const double s = std::sqrt(1.0 + y.y - x.x - z.z) * 2;
    q = {(y.x + x.y) / s, 0.25 * s, (z.y + y.z) / s, (z.x - x.z) / s};
  } else {
    const double s = std::sqrt(1.0 + z.z - x.x - y.y) * 2;
    q = {(z.x + x.z) / s, (z.y + y.z) / s, 0.25 * s, (x.y - y.x) / s};
  }
  const double n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
  return {q.x / n, q.y / n, q.z / n, q.w / n};
}

// The body's facing: the head's yaw, but only turned once the head looks more than 35 degrees away (so looking around
// doesn't swing the holsters), then eased round. One per thread (the game thread grabs, the render thread draws).
struct BodyYaw {
  double yaw = 0;
  bool init = false;
  DWORD last = 0;
  double Update(const Quat& head) {
    const Vec3 f = xrmath::Rotate(head, {0, 0, -1});
    const double want = std::atan2(-f.x, -f.z);
    const DWORD now = GetTickCount();
    const double dt = init ? std::min(0.1, (now - last) / 1000.0) : 0;
    last = now;
    if (!init) return init = true, yaw = want;
    double d = std::remainder(want - yaw, 2 * xrmath::kPi);
    if (std::fabs(d) > 35 * xrmath::kPi / 180) yaw += d * std::min(1.0, dt * 4);
    return yaw;
  }
};

Quat YawQuat(double yaw) { return {0, std::sin(yaw / 2), 0, std::cos(yaw / 2)}; }

double Side() { return mod::Cfg()->GetEnum("input.dominant_hand", "right") == "left" ? -1.0 : 1.0; }

// A holster in LOCAL space: offsets in the body frame (x right, y up, z back) from the head.
Vec3 HolsterPos(Gun gun, const Vec3& head, double yaw) {
  auto cfg = mod::Cfg();
  const double s = Side();
  const Vec3 off = gun == kPistol ? Vec3{0.20 * s, -cfg->GetFloat("weapons.pistol_holster_drop_m", 0.62), 0.0}
                                  : Vec3{0.12 * s, -0.10, 0.20};
  return Add(head, xrmath::Rotate(YawQuat(yaw), off));
}

// 6x: the magazine pouch, on the hip away from the guns.
Vec3 PouchPos(const Vec3& head, double yaw) {
  const Vec3 off{-0.20 * Side(), -mod::Cfg()->GetFloat("weapons.pistol_holster_drop_m", 0.62), 0.02};
  return Add(head, xrmath::Rotate(YawQuat(yaw), off));
}

// 9b (user: "lets work on the gameplay features that aren't available yet like the frag grenades in the assault loadouts or
// whatever throwable objects sam has"): his gadget pouch, on the front of the belt on the off-hand side (body frame: x right,
// y up, z back; input.gadget_belt_*): a free hand's grip there takes out a grenade or flare (throwing).
Vec3 GadgetOffset() {
  auto cfg = mod::Cfg();
  return {cfg->GetFloat("input.gadget_belt_x", -0.10) * Side(), -cfg->GetFloat("input.gadget_belt_drop_m", 0.56), -cfg->GetFloat("input.gadget_belt_forward_m", 0.14)};
}
double g_gameYaw = 0;  // The body's facing, on the game thread (OnPlayerTick).
bool g_haveGameYaw = false;

// 7c (user: "make the ... reload pouch visible on your body"): a dark webbing pouch, its flap closed over two
// magazine tops, upright on the hip (pouch frame: x right, y up, z back).
void BuildPouch(mesh::Builder& b) {
  // 8d (user: "the ammo pouch sticks out because it doesn't blend in with the lighting of the environment"): the mod's
  // models aren't lit by the game, so it's darkened (weapons.pouch_brightness) to sit in SCCT's mostly dark scenes.
  const double k = std::clamp(mod::Cfg()->GetFloat("weapons.pouch_brightness", 0.35), 0.0, 2.0);
  const Vec3 cloth{0.11 * k, 0.12 * k, 0.10 * k}, flap{0.08 * k, 0.09 * k, 0.075 * k}, stitch{0.05 * k, 0.05 * k, 0.045 * k}, metal{0.16 * k, 0.16 * k, 0.17 * k};
  mesh::Box(b, {0, -0.01, 0}, 0.045, 0.065, 0.024, cloth, 0.25);
  mesh::Box(b, {0, 0.050, -0.004}, 0.047, 0.020, 0.028, flap, 0.3);       // The flap over the top.
  mesh::Box(b, {0, 0.036, -0.030}, 0.012, 0.010, 0.004, metal, 0.4);       // Its snap.
  mesh::Box(b, {0, -0.01, -0.025}, 0.040, 0.004, 0.002, stitch, 0.5);      // A strap across the front.
  mesh::Box(b, {-0.018, 0.074, -0.004}, 0.012, 0.006, 0.010, metal, 0.3);  // Two magazine tops under the flap.
  mesh::Box(b, {0.018, 0.074, -0.004}, 0.012, 0.006, 0.010, metal, 0.3);
}

// The holstered gun's pose: the pistol muzzle down with the slide forward; the SC-20K across the back, muzzle up
// towards the other shoulder, its top facing back.
void HolsteredPose(Gun gun, const Vec3& head, double yaw, Quat& q, Vec3& t) {
  const Quat body = YawQuat(yaw);
  t = HolsterPos(gun, head, yaw);
  Vec3 x, y, z;
  if (gun == kPistol) {
    y = {0, 0, -1}, z = {0, 1, 0};
  } else {
    const double s = Side();
    y = {0, 0, 1}, z = xrmath::Normalize({0.5 * s, -0.85, 0});
  }
  x = xrmath::Cross(y, z);
  q = xrmath::Mul(body, FromBasis(x, y, z));
}

// A held gun: the main hand's aim pose (barrel along it) at its grip position, nudged by weapons.offset_*_cm in the
// gun's frame. With a support hand, the barrel turns to point from the main hand through it (the hand's roll kept).
// 7n (user: "a way I can hit a button in the game while holding an item and it'll detect what item I'm holding and I can
// adjust my positioning of my hands on the item to make the default grip more natural"): each gun's own placement in the
// hand, saved by the in-game adjustment (OnPlayerTick): a turn and a shift in the gun's frame, applied after the
// default pose. weapons.adjust_<pistol|rifle>_x/y/z (cm) and _qx/qy/qz/qw.
// 8p (user: "when I started on the left hand on the same gun ... it seemed to override the other hand and they should be
// separate"): each hand has its own, weapons.adjust_<gun>_<l|r>_*, once saved (_saved); till then the old shared one.
const char* GunKey(int gun) { return gun == kRifle ? "rifle" : "pistol"; }
std::string AdjustKey(int gun, int hand) {
  const std::string shared = std::string("weapons.adjust_") + GunKey(gun) + "_";
  if (hand < 0 || hand > 1) return shared;
  const std::string own = shared + (hand ? "r_" : "l_");
  return mod::Cfg()->GetFloat(own + "saved", 0) > 0.5 ? own : shared;
}
void Adjustment(int gun, int hand, Quat& q, Vec3& t) {
  // 8p (optimisation): read from the settings (9 lookups, keys built as strings) only when they're a new set (a reload or
  // a save, mod::CfgGeneration); it's asked for several times a frame - placing, drawing, the laser, the ammo - on the game
  // and render threads, so each thread keeps its own.
  struct Entry {
    unsigned gen = 0;  // mod::CfgGeneration() it was read at (0: never).
    Quat q{0, 0, 0, 1};
    Vec3 t{};
  };
  thread_local Entry cache[2][3];  // [gun: pistol, rifle][hand: left, right, shared]
  Entry& e = cache[gun == kRifle ? 1 : 0][hand == 0 || hand == 1 ? hand : 2];
  const unsigned gen = mod::CfgGeneration();  // (Read before the settings: a reload in between is caught next time.)
  if (e.gen != gen) {
    auto cfg = mod::Cfg();
    const std::string k = AdjustKey(gun, hand);
    e.t = {cfg->GetFloat(k + "x", 0) / 100, cfg->GetFloat(k + "y", 0) / 100, cfg->GetFloat(k + "z", 0) / 100};
    Quat r{cfg->GetFloat(k + "qx", 0), cfg->GetFloat(k + "qy", 0), cfg->GetFloat(k + "qz", 0), cfg->GetFloat(k + "qw", 1)};
    const double n = std::sqrt(r.x * r.x + r.y * r.y + r.z * r.z + r.w * r.w);
    e.q = n > 1e-6 ? Quat{r.x / n, r.y / n, r.z / n, r.w / n} : Quat{0, 0, 0, 1};
    e.gen = gen;
  }
  q = e.q, t = e.t;
}

void HeldPose(const Pose& grip, const Pose& aim, const Pose* support, Quat& q, Vec3& t, int gun = kNone, int hand = -1);
void DefaultHeldPose(const Pose& grip, const Pose& aim, const Pose* support, Quat& q, Vec3& t) {
  auto cfg = mod::Cfg();
  q = aim.orientation;
  if (support && support->valid) {
    const Vec3 f = xrmath::Normalize(xrmath::Sub(support->position, grip.position));
    const Vec3 upHint = xrmath::Rotate(aim.orientation, {0, 1, 0});
    const Vec3 z = Mul(f, -1);
    Vec3 x = xrmath::Cross(upHint, z);
    if (xrmath::Length(x) > 1e-4) {
      x = xrmath::Normalize(x);
      q = FromBasis(x, xrmath::Cross(z, x), z);
    }
  }
  const Vec3 off{cfg->GetFloat("weapons.offset_x_cm", 0) / 100, cfg->GetFloat("weapons.offset_y_cm", -2) / 100,
                 cfg->GetFloat("weapons.offset_z_cm", 1) / 100};
  t = Add(grip.position, xrmath::Rotate(q, off));
}

// 7w (user: "giving the rifle recoil when not holding with 2 hands"): each SC-20K round fired with one hand kicks the
// gun up and back in the hand; the kick dies away (weapons.rifle_recoil_recover_s) and stacks under automatic fire,
// so the barrel climbs. The shot's aim is the barrel's, so following rounds go where it's kicked to. Two hands: none.
std::atomic<double> g_kick{0}, g_kickAt{0};
double NowS() {
  static LARGE_INTEGER f{};
  if (!f.QuadPart) QueryPerformanceFrequency(&f);
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return double(c.QuadPart) / double(f.QuadPart);
}
double KickNow() {
  const double tau = std::max(0.01, mod::Cfg()->GetFloat("weapons.rifle_recoil_recover_s", 0.14));
  return g_kick * std::exp(-(NowS() - g_kickAt) / tau);
}
void Kick() {
  g_kick = std::min(KickNow() + 1.0, mod::Cfg()->GetFloat("weapons.rifle_recoil_max_stack", 4));
  g_kickAt = NowS();
}

// 9b (user: "where the hand lays it doesn't adjust the pre-made model adjustments I made ... anything that'll make it
// easier to adjust how comfy it is to shoot"): held in two hands, the SC-20K used to turn inside Sam's hand to run from
// the trigger hand to the other hand, so his hand slid off the place the hand editor gave the gun. Now (on by default) the
// trigger hand's whole pose turns instead (xr::SetHandSwing, worked out each tick in UpdateTwoHandSwing): the gun stays
// exactly where the editor put it in his hand, and the hold-X comfort offset (body::HandAdjustTick) moves both as one.
bool KeepGripTwoHanded() { return mod::Cfg()->GetBool("weapons.two_hand_keep_grip", true); }

// The gun in the hand: the default pose, then that gun's saved adjustment (7n), then the one-handed rifle's kick (7w).
void HeldPose(const Pose& grip, const Pose& aim, const Pose* support, Quat& q, Vec3& t, int gun, int hand) {
  const bool twoHands = support && support->valid;
  // Steered between the hands inside Sam's grip (the old way), or kept in his grip as placed (9b: the hand turns).
  // 9b: and only when the front hand steers at all (weapons.two_hand_steer; off: the gun goes where the trigger hand points).
  const bool steer = twoHands && mod::Cfg()->GetBool("weapons.two_hand_steer", true) && !(gun == kRifle && KeepGripTwoHanded());
  DefaultHeldPose(grip, aim, steer ? support : nullptr, q, t);
  if (gun == kNone) return;
  Quat aq;
  Vec3 at;
  Adjustment(gun, hand, aq, at);
  t = Add(t, xrmath::Rotate(q, at));
  if (!steer) q = xrmath::Mul(q, aq);  // Steered between the hands, the barrel runs between them: shifted only.
  if (gun == kRifle && !twoHands) {
    const double r = KickNow();
    if (r > 0.005) {
      auto cfg = mod::Cfg();
      const double deg = cfg->GetFloat("weapons.rifle_recoil_deg", 14), back = cfg->GetFloat("weapons.rifle_recoil_back_cm", 8) / 100;  // 8f: doubled (user: "more kick back")
      // The barrel (-Z) tips up about the hand, and the gun slides back (+Z) and a little up.
      t = Add(t, xrmath::Rotate(q, {0, r * back * 0.25, r * back}));
      q = xrmath::Mul(q, xrmath::PitchQuat(r * deg * xrmath::kPi / 180));
    }
  }
}

// 7n: the adjustment in progress - the gun frozen where it was (tracking space) while the hand finds its place on it.
// 7v: or a magazine in the other hand (mag: its gun), frozen the same way.
struct GripAdjust {
  int gun = kNone, hand = -1;
  bool mag = false;
  Quat q{0, 0, 0, 1};
  Vec3 t{0, 0, 0};
} g_adjust;

// 7v (user: "adjust how open Sam's hands are for specific functions ... how open the hand is around [the magazine]"):
// how closed each hand is for each job, 0 open .. 1 a fist (body.curl_<job>, -1 = the default for that job), used by
// the gloves and by Sam's own fingers. While an item is adjusted, the adjusting hands' thumbsticks (up opens, down
// closes) set it live; the save stores it.
const char* const kJobNames[kJobCount] = {"", "pistol", "rifle", "front", "mag", "knife"};
const float kJobDefault[kJobCount] = {0.f, 0.80f, 0.80f, 0.88f, 0.75f, 0.85f};  // Where the stick starts from.
std::atomic<float> g_liveCurl[kJobCount] = {-1.f, -1.f, -1.f, -1.f, -1.f, -1.f};
DWORD g_curlStickAt[2] = {0, 0};

// A magazine's own placement in the hand that holds it, per gun (the in-game adjustment): weapons.mag_adjust_<gun>_*.
void MagAdjustment(int gun, Quat& q, Vec3& t) {
  auto cfg = mod::Cfg();
  const std::string k = std::string("weapons.mag_adjust_") + GunKey(gun) + "_";
  t = {cfg->GetFloat(k + "x", 0) / 100, cfg->GetFloat(k + "y", 0) / 100, cfg->GetFloat(k + "z", 0) / 100};
  q = {cfg->GetFloat(k + "qx", 0), cfg->GetFloat(k + "qy", 0), cfg->GetFloat(k + "qz", 0), cfg->GetFloat(k + "qw", 1)};
  const double n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
  q = n > 1e-6 ? Quat{q.x / n, q.y / n, q.z / n, q.w / n} : Quat{0, 0, 0, 1};
}
// The magazine held by `hand` (tracking space): the hand's aim frame at its grip, then the gun's saved placement.
void MagPose(int gun, int hand, Quat& q, Vec3& t) {
  Quat aq;
  Vec3 at;
  MagAdjustment(gun, aq, at);
  q = xr::Hand(hand).aim.orientation;
  t = Add(xr::Hand(hand).grip.position, xrmath::Rotate(q, at));
  q = xrmath::Mul(q, aq);
}

Pose FromXr(const xr::HeadPose& p) { return {p.valid, p.orientation, p.position}; }

// 7e: with the game's SC-20K, where Sam holds its front - its foregrip attachment (EForegripAttach), in the held gun's
// frame, measured each tick on the game thread - nudged by weapons.foregrip_*_cm (gun frame: x right, y up, z back).
std::atomic<float> g_fgLocal[3] = {0.f, 0.f, 0.f};
std::atomic<bool> g_fgValid{false};
Vec3 ForegripWorld(const Quat& q, const Vec3& t) {
  auto cfg = mod::Cfg();
  if (g_fgValid && cfg->GetBool("weapons.game_models", true)) {
    const Vec3 local{g_fgLocal[0] + cfg->GetFloat("weapons.foregrip_x_cm", 0) / 100, g_fgLocal[1] + cfg->GetFloat("weapons.foregrip_y_cm", 0) / 100,
                     g_fgLocal[2] + cfg->GetFloat("weapons.foregrip_z_cm", 0) / 100};
    return Add(t, xrmath::Rotate(q, local));
  }
  return Add(t, xrmath::Rotate(q, {guns::kRifleForegrip[0], guns::kRifleForegrip[1], guns::kRifleForegrip[2]}));
}

// --- The game's own guns (user, 2026-11-02: "We need to get Sams actual hands and guns"; the knife precedent, 5r).
// Recon (v22 level 1): Sam carries EF2000 "EF" (the SC-20K; its scope / grip / stock / foregrip / launcher are separate
// actors based on it) on his bone tagF2000Away and EFn7 "EFn" (the pistol) on tagF57Away, both static meshes based on
// him. Drawn, the gun is detached (Actor.DetachFromBone) and its Location / Rotation written every tick at the hand;
// its attachments, which don't follow a written Location, are carried at their offsets in its frame. Let go, it is
// attached back to its bone. Model axes are live settings (weapons.model_forward_axis / model_up_axis, like the knife).
struct Child {
  uintptr_t actor;
  Vec3 rel, ax[3];  // Its offset and axes in the gun's frame (UE axes).
};
struct GameGun {
  const char* cls;
  uintptr_t actor = 0, pawn = 0, level = 0;
  int32_t bone = 0;  // The bone it hangs on (read before taking it).
  bool out = false;
  std::vector<Child> kids;
  int settle = 0;  // 6v: ticks left to carry the attachments after it went back on Sam.
  int mag = 0;      // 6x: 0 in the gun, 1 falling out, 2 out (in the pouch), 3 in the other hand.
  int magHand = -1;
  Vec3 fallPos{}, fallVel{};
  int fallTicks = 0;
  std::vector<std::pair<uintptr_t, uint32_t>> hiddenWas;  // 6y: each actor's bHidden word when it was taken (restored on put-back).
  // 7h (user: "Guns reload automatically, stop that"): the magazine count last tick, so a refill the game makes by itself
  // is undone (the mod's magazines are the only reload).
  int32_t clipWas = -1;
  // 7h ("when reloading and ammo runs out the reload sound kept playing"): with the magazine empty the game kept starting
  // its reload every 2 s (its sound each time; the refill undone). So while it's empty the spare rounds are kept here
  // instead of in TotalAmmo: the game sees no ammo to reload with. They go back when a magazine is seated.
  int32_t heldSpare = 0;
  uintptr_t clipActor = 0;
};
GameGun g_games[3] = {{""}, {"EFn7"}, {"EF2000"}};  // By Gun.
struct Off {
  bool tried = false;
  int pawn = -1, base = -1, location = -1, rotation = -1, attachBone = -1, level = -1;
  uintptr_t attach = 0, detach = 0;
} g_off;

// UE rotator <-> axes (FRotationMatrix).
void RotAxes(const int32_t r[3], Vec3 ax[3]) {
  const double p = r[0] / xrmath::kUnitsPerRadian, y = r[1] / xrmath::kUnitsPerRadian, l = r[2] / xrmath::kUnitsPerRadian;
  const double sp = std::sin(p), cp = std::cos(p), sy = std::sin(y), cy = std::cos(y), sr = std::sin(l), cr = std::cos(l);
  ax[0] = {cp * cy, cp * sy, sp};
  ax[1] = {sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp};
  ax[2] = {-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp};
}
void AxesRot(const Vec3 ax[3], int32_t r[3]) {
  const double yaw = std::atan2(ax[0].y, ax[0].x), pitch = std::atan2(ax[0].z, std::hypot(ax[0].x, ax[0].y));
  const Vec3 ya{-std::sin(yaw), std::cos(yaw), 0};
  const double roll = std::atan2(xrmath::Dot(ax[2], ya), xrmath::Dot(ax[1], ya));
  r[0] = xrmath::ToUnits(pitch), r[1] = xrmath::ToUnits(yaw), r[2] = xrmath::ToUnits(roll);
}

bool IsActor(uintptr_t o) {
  uintptr_t c = ue::ObjClass(o);
  for (int i = 0; c && i < 32; ++i, c = ue::Read<uintptr_t>(c + 0x28))
    if (ue::ObjName(c) == "Actor") return true;
  return false;
}

Vec3 ReadVec(uintptr_t a, int off) { return {ue::Read<float>(a + off), ue::Read<float>(a + off + 4), ue::Read<float>(a + off + 8)}; }
void WriteVec(uintptr_t a, int off, const Vec3& v) {
  float* f = reinterpret_cast<float*>(a + off);
  f[0] = float(v.x), f[1] = float(v.y), f[2] = float(v.z);
}
void ReadRot(uintptr_t a, int32_t r[3]) {
  for (int i = 0; i < 3; ++i) r[i] = ue::Read<int32_t>(a + g_off.rotation + 4 * i);
}
void WriteRot(uintptr_t a, const int32_t r[3]) {
  int32_t* p = reinterpret_cast<int32_t*>(a + g_off.rotation);
  p[0] = r[0], p[1] = r[1], p[2] = r[2];
}

// 7c ("gun models still aren't appearing"): a Location written straight into memory doesn't tell the engine the actor
// moved - its zone and its place in the level's actor hash (what the renderer culls by) stay where it was taken off
// Sam, so it's drawn only while that old spot is in view. Actor.SetLocation moves it the engine's way; the direct write
// stays as the fallback (and when weapons.engine_move is off).
std::atomic<int> g_moveFails{0};
void MoveActor(uintptr_t a, const Vec3& v) {
  static const uintptr_t fn = ue::FindObject("SetLocation", "Function", "Actor");
  if (fn && mod::Cfg()->GetBool("weapons.engine_move", true)) {
    alignas(8) uint8_t parms[64] = {};
    float* f = reinterpret_cast<float*>(parms);
    f[0] = float(v.x), f[1] = float(v.y), f[2] = float(v.z);
    const uint16_t ret = ue::Read<uint16_t>(fn + 0x76);
    if (camera::CallFunction(a, fn, parms) && (ret >= sizeof parms || parms[ret])) return;
    ++g_moveFails;
  }
  if (!throwing::ActorCollides(a)) WriteVec(a, g_off.location, v);  // 9d: never round the engine for one in the collision hash.
}

bool StillOurs(const GameGun& g, uintptr_t pawn) {
  if (!g.actor || !ue::IsLive(g.actor) || ue::ObjName(ue::ObjClass(g.actor)) != g.cls) return false;
  return g.out || ue::Read<uintptr_t>(g.actor + g_off.base) == pawn;
}

// --- 6x: aiming along the barrel and manual reloads (user, 2026-11-03: "bullets come out of where the barrel is
// pointing"; "a button drop the magazine ... an ammo pouch on the players left hip that gives them more clips"; "note
// the sounds that play when Sam reloads, try syncing those up with the actions"). Recon (weapons recon notes):
// EWeapon.AmmoPool {ClipAmmo, ClipCapacity, TotalAmmo, BulletType} - TotalAmmo is every round, the magazine's too (7d:
// the game counts it down per shot; the log had it at -29), EWeapon.Magazine (the magazine actor, FN2000_SAM_Mag / FN57_SAM_Mag), MuzzleOffset; EPlayerController.m_targetLocation is the point the shot goes to; reload
// sounds are Sound objects played with Actor.PlaySound.
struct ReloadOff {
  bool tried = false;
  int ammo = -1, magazine = -1, muzzle = -1, target = -1, hiddenWord = -1;
  uint32_t hiddenMask = 0;
  uintptr_t playSound = 0, fireFns[8] = {}, reloadFns[7] = {};  // 7w: 4..7 the alternate fire.
} g_ro;
Vec3 g_aimPoint{}, g_aimDir{0, 0, 1};  // 7h: the laser's spot and the barrel's direction (world).
Vec3 g_muzzleWorld{};  // 7y: where the laser starts (the muzzle, world).
uintptr_t g_laserHit = 0;  // 7z: what the laser stopped on (logged against where shots land).
std::atomic<bool> g_aimValid{false};
uintptr_t g_controller = 0;

void ResolveReload() {
  if (g_ro.tried) return;
  g_ro.tried = true;
  g_ro.ammo = ue::OffsetOf("EWeapon", "AmmoPool"), g_ro.magazine = ue::OffsetOf("EWeapon", "Magazine");
  g_ro.muzzle = ue::OffsetOf("EWeapon", "MuzzleOffset"), g_ro.target = ue::OffsetOf("EPlayerController", "m_targetLocation");
  if (const uintptr_t prop = ue::FindProperty("Actor", "bHidden")) {
    g_ro.hiddenWord = ue::PropertyOffset(prop);
    g_ro.hiddenMask = ue::Read<uint32_t>(prop + ue::GetLayout().propOffset + 0x10);
  }
  g_ro.playSound = ue::FindObject("PlaySound", "Function", "Actor");
  g_ro.fireFns[0] = ue::FindObject("Fire", "Function", "EPlayerController");
  g_ro.fireFns[1] = ue::FindObject("ProcessFire", "Function", "EPlayerController");
  g_ro.fireFns[2] = ue::FindObject("Fire", "Function", "EWeapon");
  g_ro.fireFns[3] = ue::FindObject("FireWeapon", "Function", "EWeapon");
  g_ro.fireFns[4] = ue::FindObject("AltFire", "Function", "EPlayerController");
  g_ro.fireFns[5] = ue::FindObject("ProcessAltFire", "Function", "EPlayerController");
  g_ro.fireFns[6] = ue::FindObject("AltFire", "Function", "EWeapon");
  g_ro.fireFns[7] = ue::FindObject("AltFireWeapon", "Function", "EWeapon");
  LOG_I("weapons", "alternate fire functions: %s %s %s %s", g_ro.fireFns[4] ? "ok" : "-", g_ro.fireFns[5] ? "ok" : "-", g_ro.fireFns[6] ? "ok" : "-",
        g_ro.fireFns[7] ? "ok" : "-");
  // 7h: the game's own reloads (the reload button, an empty magazine), skipped while the mod does the reloading.
  const char* const reloads[7][2] = {{"ProcessReload", "EPlayerController"}, {"Reload", "EPlayerController"}, {"MayReload", "EPlayerController"},
                                     {"Reload", "EWeapon"}, {"ForceReload", "EWeapon"}, {"ReloadAmmo", "EWeapon"}, {"StepReload", "EWeapon"}};
  for (int i = 0; i < 7; ++i) g_ro.reloadFns[i] = ue::FindObject(reloads[i][0], "Function", reloads[i][1]);
  LOG_I("weapons", "reload: ammo +0x%X, magazine +0x%X, aim target +0x%X, PlaySound %s", g_ro.ammo, g_ro.magazine, g_ro.target,
        g_ro.playSound ? "ok" : "MISSING");
}

int32_t* Ammo(uintptr_t gun) { return g_ro.ammo >= 0 && gun ? reinterpret_cast<int32_t*>(gun + g_ro.ammo) : nullptr; }
// 7d: spares = total - magazine; 7h: plus those kept aside while the magazine is empty.
int32_t Spares(const GameGun& g, const int32_t* a) { return std::max(a[2] - a[0], 0) + g.heldSpare; }
uintptr_t MagActor(const GameGun& g) {
  const uintptr_t m = g_ro.magazine >= 0 && g.actor ? ue::Read<uintptr_t>(g.actor + g_ro.magazine) : 0;
  return ue::IsLive(m) ? m : 0;
}
void SetActorHidden(uintptr_t a, bool hide) {
  if (!a || g_ro.hiddenWord < 0 || !g_ro.hiddenMask) return;
  if (!hide && modelcap::Busy()) return;  // 8k: the hand editor's capture hides the gun on purpose (its draws are what go).
  uint32_t* w = reinterpret_cast<uint32_t*>(a + g_ro.hiddenWord);
  *w = hide ? (*w | g_ro.hiddenMask) : (*w & ~g_ro.hiddenMask);
}

// One of the game's sounds, by name, played on an actor.
void PlaySnd(uintptr_t actor, const char* name) {
  static std::vector<std::pair<std::string, uintptr_t>> cache;
  uintptr_t snd = 0;
  bool known = false;
  for (auto& [n, s] : cache)
    if (n == name) snd = s, known = true;
  if (!known) cache.push_back({name, snd = ue::FindObject(name, "Sound")});
  if (!snd || !g_ro.playSound || !actor) {
    LOG_D("weapons", "sound %s: %s", name, snd ? "no actor" : "not loaded");
    return;
  }
  struct {
    uintptr_t sound;
    uint32_t slot;
    float fade;
    uint32_t fadeType;
    float db;
    uint32_t mask, lipSynch, ret;
  } p{snd, 0, 0.f, 0, 0.f, 0, 0, 0};
  camera::CallFunction(actor, g_ro.playSound, &p);
}
// 7z: a Sound object (the gun's own, from its properties).
void PlaySndObj(uintptr_t actor, uintptr_t snd) {
  if (!snd || !g_ro.playSound || !actor) return;
  struct {
    uintptr_t sound;
    uint32_t slot;
    float fade;
    uint32_t fadeType;
    float db;
    uint32_t mask, lipSynch, ret;
  } p{snd, 0, 0.f, 0, 0.f, 0, 0, 0};
  camera::CallFunction(actor, g_ro.playSound, &p);
}

struct Pending {  // A sound a few ticks later (the bolt after the magazine).
  uintptr_t actor = 0;
  const char* name = nullptr;
  int ticks = 0;
} g_pendingSound;

// The magazine well in the world: where the magazine actor sits in the gun's frame (from its attachment record).
bool MagWell(const GameGun& g, Vec3& out) {
  const uintptr_t m = MagActor(g);
  for (const Child& c : g.kids) {
    if (c.actor != m) continue;
    Vec3 gx[3];
    int32_t rot[3];
    ReadRot(g.actor, rot), RotAxes(rot, gx);
    const Vec3 loc = ReadVec(g.actor, g_off.location);
    out = Add(Add(Add(loc, Mul(gx[0], c.rel.x)), Mul(gx[1], c.rel.y)), Mul(gx[2], c.rel.z));
    return true;
  }
  return false;
}

void Eject(GameGun& g, Gun gun) {
  int32_t* a = Ammo(g.actor);
  const uintptr_t m = MagActor(g);
  if (!a || !m || g.mag != 0) return;
  a[2] = std::max(a[2], a[0]), a[0] = 0;  // 7d: the rounds stay in the total (TotalAmmo counts the magazine too).
  g.mag = 1, g.fallTicks = 0, g.fallPos = ReadVec(m, g_off.location), g.fallVel = {0, 0, 0};
  // 7z (user: "whenever I reloaded the rifle it would play entirely different sound effects"): the FN2000 "M4" sounds
  // weren't its magazine's; both guns use Sam's own reload foley (as the pistol did).
  PlaySnd(g.actor, "Play_Fol_ReloStSpFd1");
  LOG_I("weapons", "%s magazine out (spares %d)", gun == kRifle ? "SC-20K" : "pistol", a[2] + g.heldSpare);  // All spare now.
}

void Seat(GameGun& g, Gun gun, int hand) {
  int32_t* a = Ammo(g.actor);
  if (!a) return;
  a[2] = std::max(a[2], 0) + g.heldSpare, g.heldSpare = 0;
  const int32_t n = std::min(a[1], std::max(a[2], 0));
  a[0] = n;  // The total already holds them.
  g.clipWas = n;
  g.mag = 0, g.magHand = -1;
  SetActorHidden(MagActor(g), false);
  PlaySnd(g.actor, "Play_Fol_ReloStSpFd2");
  {
    static const int rs = ue::OffsetOf("EWeapon", "ReloadSound");
    static bool logged[3] = {false, false, false};
    if (rs >= 0 && !logged[gun]) {
      const uintptr_t s = ue::Read<uintptr_t>(g.actor + rs);
      logged[gun] = true, LOG_I("weapons", "%s's own reload sound: %s", GunKey(gun), s ? ue::ObjName(s).c_str() : "none");
    }
  }
  xr::Pulse(hand, 0.7f, 0.06f);
  LOG_I("weapons", "%s magazine in: %d rounds (spares %d)", gun == kRifle ? "SC-20K" : "pistol", a[0], a[2] - a[0]);
}

// 6y ("lot of times the models are invisible entirely"): while in hand the gun and its attachments are kept visible -
// the game sets Actor.bHidden / bOwnerNoSee on a weapon by itself (holstered, first-person moments). The flags are put
// back as they were when it goes back on Sam.
struct BoolProp {
  int word = -2;
  uint32_t mask = 0;
};
BoolProp g_ownerNoSee;
bool GameHid(const GameGun& g, uintptr_t a) {
  for (const auto& [actor, word] : g.hiddenWas)
    if (actor == a) return (word & g_ro.hiddenMask) != 0;
  return false;
}
void ForceVisible(GameGun& g) {
  if (g_ownerNoSee.word == -2) {
    const uintptr_t prop = ue::FindProperty("Actor", "bOwnerNoSee");
    g_ownerNoSee.word = prop ? ue::PropertyOffset(prop) : -1;
    g_ownerNoSee.mask = prop ? ue::Read<uint32_t>(prop + ue::GetLayout().propOffset + 0x10) : 0;
  }
  const uintptr_t mag = MagActor(g);
  auto clear = [&](uintptr_t a) {
    if (!ue::IsLive(a) || (a == mag && g.mag != 0 && g.mag != 3)) return;
    SetActorHidden(a, false);
    if (g_ownerNoSee.word >= 0 && g_ownerNoSee.mask) *reinterpret_cast<uint32_t*>(a + g_ownerNoSee.word) &= ~g_ownerNoSee.mask;
  };
  clear(g.actor);
  // 7d ("the rifle had a weird light at the end of the barrel that never went away"): the muzzle flash is an
  // attachment the game shows only for a shot - it's left to the game. 7g ("on the pistol ... at all times there is a red
  // glowing thing on the right hand side"): the pistol's flash and laser are plain EWeaponAttachments, so any attachment
  // the game had hidden when the gun was first taken is left to the game too.
  for (const Child& c : g.kids)
    if (ue::IsLive(c.actor) && ue::ObjName(ue::ObjClass(c.actor)).find("MuzzleFlash") == std::string::npos && !GameHid(g, c.actor)) clear(c.actor);
}

// Each tick with the gun in hand: the falling magazine, the one in the other hand (seated near the well), the aim.
bool GunRot(const Quat& q, const Vec3& t, int32_t rot[3]);  // Below (7q: the magazine in the other hand).
void UpdateMagazine(GameGun& g, Gun gun, const Vec3& muzzleWorld, const Vec3& barrel) {
  const uintptr_t m = MagActor(g);
  if (g.mag == 1 && m) {  // Falling out.
    g.fallVel.z -= 980.0 / 60.0;
    g.fallPos = Add(g.fallPos, Mul(g.fallVel, 1.0 / 60.0));
    MoveActor(m, g.fallPos);
    if (++g.fallTicks > 50) g.mag = 2, SetActorHidden(m, true);
  }
  if (g.mag == 3 && m && g.magHand >= 0) {  // In the other hand: follows it; near the well it seats.
    const xr::HeadPose& hp = xr::Hand(g.magHand).grip;
    const xr::HeadPose& ap = xr::Hand(g.magHand).aim;
    // 7v: where it sits in the hand is the gun's saved placement (weapons.mag_adjust_<gun>_*), frozen while adjusted.
    const bool frozen = g_adjust.mag && g_adjust.gun == gun;
    Quat mq{0, 0, 0, 1};
    Vec3 mt = hp.position;
    if (frozen) mq = g_adjust.q, mt = g_adjust.t;
    else if (hp.valid && ap.valid) MagPose(gun, g.magHand, mq, mt);
    Vec3 w;
    if (hp.valid && camera::TrackingToWorld(mt, w)) {
      // 7q (user: "allow me to rotate the magazine with my left hand, feels very jarring if it stays stationary no matter
      // what direction my hand goes"): it turns with the hand, as it would sit in a gun that hand held (the gun's turn
      // before 7q); weapons.mag_follows_hand.
      int32_t rot[3];
      if (!mod::Cfg()->GetBool("weapons.mag_follows_hand", true) || (!frozen && !ap.valid) || !GunRot(mq, mt, rot)) ReadRot(g.actor, rot);
      MoveActor(m, w);
      WriteRot(m, rot);
      camera::FollowView(m);  // 7z.
      Vec3 well;
      if (!frozen && MagWell(g, well) && xrmath::Length(xrmath::Sub(w, well)) < mod::Cfg()->GetFloat("weapons.mag_seat_cm", 12)) Seat(g, gun, g.magHand);
    }
  }
  // The shot goes where the barrel points: the aim target, far down the barrel line.
  if (g_controller && g_ro.target >= 0) {
    g_aimPoint = Add(muzzleWorld, Mul(barrel, 6000.0)), g_aimDir = barrel;  // UpdateLaser moves it onto the spot hit.
    g_aimValid = true;
    WriteVec(g_controller, g_ro.target, g_aimPoint);
  }
}

// The bone a gun hangs from on Sam (its holster): the one it was taken from this session, else the game's (seen in the
// logs: the pistol tagF57Away, the rifle tagF2000Away). -1 if the name isn't in the game's name table.
int HolsterBone(const GameGun& g) {
  if (g.bone > 0) return g.bone;
  const char* want = strcmp(g.cls, "EFn7") == 0 ? "tagF57Away" : strcmp(g.cls, "EF2000") == 0 ? "tagF2000Away" : nullptr;
  if (!want) return -1;
  static int found[2] = {-2, -2};
  int& f = found[strcmp(g.cls, "EFn7") == 0 ? 0 : 1];
  if (f == -2) {
    f = -1;
    for (int i = 0, n = ue::NameCount(); i < n; ++i)
      if (ue::NameOf(i) == want) {
        f = i;
        break;
      }
  }
  return f;
}

void SaveParts(const GameGun& g);     // 9g (below).
void RestoreParts(const GameGun& g);  // 9g (below).
uintptr_t FindGameGun(GameGun& g, uintptr_t pawn, uintptr_t level) {
  // 6g: a level reload frees the guns (the pawn can come back at the same address): checked every tick.
  if (g.pawn == pawn && g.level == level && StillOurs(g, pawn)) return g.actor;
  static DWORD lastLook[3] = {};
  const int slot = &g - g_games;
  if (g.pawn == pawn && g.level == level && !g.actor && GetTickCount() - lastLook[slot] < 2000) return 0;  // Not on this Sam.
  lastLook[slot] = GetTickCount();
  g.actor = 0, g.pawn = pawn, g.level = level, g.out = false, g.kids.clear();
  const uintptr_t cls = ue::FindObject(g.cls, "Class");
  if (cls)
    for (uintptr_t a : ue::FindInstancesOf(cls, 8))
      if (ue::IsLive(a) && ue::Read<uintptr_t>(a + g_off.base) == pawn) g.actor = a;
  // 2026-12-08 (user's clip: after loading a save "the guns stay floating in the air and I can't pull them off my body";
  // the log: "game gun EFn7: none on Sam" every 2 s): a save made with a gun taken off Sam (in a hand) keeps it off him -
  // loaded, it hangs where it was with no Base, and nothing put it back. Sam's own gun (its Owner is Sam, in his level)
  // is hung back on its holster bone, as the game has it at a level's start.
  // 9f (the log after a load: still "none on Sam", nothing hung back - the gun's Owner wasn't Sam): these classes are
  // Sam's own (their parts are FN57_SAM / FN2000_SAM), so a stranded one in his level is his whatever its Owner says -
  // Sam, his controller or none first, then any; each one looked at is logged once a level.
  if (!g.actor && cls) {
    static const int offOwner = ue::OffsetOf("Actor", "Owner");
    static const int offController = ue::OffsetOf("Pawn", "Controller");
    const uintptr_t ctl = offController >= 0 ? ue::Read<uintptr_t>(pawn + offController) : 0;
    uintptr_t pick = 0;
    int pickRank = 99, candidates = 0;
    static uintptr_t toldLevel[3] = {};
    const bool tell = toldLevel[slot] != level;
    toldLevel[slot] = level;
    for (uintptr_t a : ue::FindInstancesOf(cls, 8)) {
      if (!ue::IsLive(a)) continue;
      const uintptr_t owner = offOwner >= 0 ? ue::Read<uintptr_t>(a + offOwner) : 0, base = ue::Read<uintptr_t>(a + g_off.base);
      const bool here = g_off.level < 0 || ue::Read<uintptr_t>(a + g_off.level) == level;
      if (tell)
        LOG_I("weapons", "game gun %s: %s - owner %s, base %s, %s", g.cls, ue::ObjName(a).c_str(), owner ? ue::ObjName(owner).c_str() : "none",
              base ? ue::ObjName(base).c_str() : "none", here ? "in Sam's level" : "another level");
      if (!here || (base && base != pawn)) continue;  // On something else (a guard, a hand of his) - not stranded.
      const int rank = owner == pawn ? 0 : owner == ctl || !owner ? 1 : 2;
      ++candidates;
      if (rank < pickRank) pick = a, pickRank = rank;
    }
    if (pickRank == 2 && candidates > 1) pick = 0;  // Owned by someone else and not the only one: not taken.
    const int bone = pick ? HolsterBone(g) : -1;
    if (const uintptr_t a = bone >= 0 ? pick : 0) {
      struct {
        uintptr_t attachment;
        int32_t bone, dummy, channel, daSource, daTarget, daTransition;
        float relPos[3];
        int32_t relRot[3];
        uint32_t ret;
      } p{a, bone, 0, 0, 0, 0, 0, {0, 0, 0}, {0, 0, 0}, 0};
      camera::CallFunction(pawn, g_off.attach, &p);
      SetActorHidden(a, false);
      const bool on = ue::Read<uintptr_t>(a + g_off.base) == pawn;
      LOG_I("weapons", "game gun %s: %s was off Sam (a loaded save) - hung back on %s: %s", g.cls, ue::ObjName(a).c_str(),
            ue::NameOf(bone).c_str(), on ? "on him now" : "still off him");
      if (on) g.actor = a, RestoreParts(g);  // 9g: its parts too.
    }
  }
  LOG_I("weapons", "game gun %s: %s", g.cls, g.actor ? ue::ObjName(g.actor).c_str() : "none on Sam");
  return g.actor;
}

// Its attachments (actors based on it), at their current offsets in its frame.
void RecordKids(GameGun& g) {
  g.kids.clear();
  Vec3 gx[3];
  int32_t gr[3];
  ReadRot(g.actor, gr), RotAxes(gr, gx);
  const Vec3 gl = ReadVec(g.actor, g_off.location);
  for (int i = 0, n = ue::ObjectCount(); i < n; ++i) {
    const uintptr_t o = ue::ObjectAt(i);
    if (!o || o == g.actor || ue::Read<uintptr_t>(o + g_off.base) != g.actor || !IsActor(o)) continue;
    Child c{o, {}, {}};
    const Vec3 d = xrmath::Sub(ReadVec(o, g_off.location), gl);
    c.rel = {xrmath::Dot(d, gx[0]), xrmath::Dot(d, gx[1]), xrmath::Dot(d, gx[2])};
    Vec3 cx[3];
    int32_t cr[3];
    ReadRot(o, cr), RotAxes(cr, cx);
    for (int a = 0; a < 3; ++a) c.ax[a] = {xrmath::Dot(cx[a], gx[0]), xrmath::Dot(cx[a], gx[1]), xrmath::Dot(cx[a], gx[2])};
    g.kids.push_back(c);
  }
  static const int staticMesh = ue::OffsetOf("Actor", "StaticMesh");
  std::string names;
  for (const Child& c : g.kids) {  // 7g: its mesh and whether the game hides it (the pistol's red glow).
    const uintptr_t m = staticMesh >= 0 ? ue::Read<uintptr_t>(c.actor + staticMesh) : 0;
    const bool hid = g_ro.hiddenWord >= 0 && (ue::Read<uint32_t>(c.actor + g_ro.hiddenWord) & g_ro.hiddenMask);
    names += " " + ue::ObjName(c.actor) + "(" + (m ? ue::ObjName(m) : std::string("-")) + (hid ? ", hidden" : "") + ")";
  }
  LOG_I("weapons", "%s attachments:%s", ue::ObjName(g.actor).c_str(), names.empty() ? " none" : names.c_str());
  if (!g.kids.empty()) SaveParts(g);  // 9g: for putting them back after a load.
}

// 9g (user's clip: after loading a save the guns were back on Sam "but the models are broken, they're missing part of the
// gun"; the log: "EFn attachments: none"): a gun's parts (magazine, slide, sights, stock, grip - EWeaponAttachment actors
// based on the gun, a static mesh) come out of a load based on nothing, left where they were. Where each one sits on its
// gun is measured whenever a level starts normally (RecordKids) and saved per gun and part (gun_parts.txt); after a load
// each stranded part of the gun (its Weapon, or Owner, the gun) is put there again and based on the gun.
struct PartPlace {
  std::string mesh;
  Vec3 rel, ax[3];
};
std::unordered_map<std::string, std::vector<PartPlace>> g_partPlaces;  // By gun class.
bool g_partsLoaded = false;
std::wstring PartsFile() { return mod::DataDir() + L"\\gun_parts.txt"; }
std::string MeshOf(uintptr_t a) {
  static const int staticMesh = ue::OffsetOf("Actor", "StaticMesh");
  const uintptr_t m = staticMesh >= 0 ? ue::Read<uintptr_t>(a + staticMesh) : 0;
  return m ? ue::ObjName(m) : std::string();
}
void LoadParts() {
  if (g_partsLoaded) return;
  g_partsLoaded = true;
  std::ifstream f(PartsFile());
  std::string cls;
  PartPlace p;
  while (f >> cls >> p.mesh >> p.rel.x >> p.rel.y >> p.rel.z >> p.ax[0].x >> p.ax[0].y >> p.ax[0].z >> p.ax[1].x >> p.ax[1].y >> p.ax[1].z >>
         p.ax[2].x >> p.ax[2].y >> p.ax[2].z)
    g_partPlaces[cls].push_back(p);
}
void SaveParts(const GameGun& g) {
  LoadParts();
  std::vector<PartPlace>& list = g_partPlaces[g.cls];
  std::vector<PartPlace> fresh;
  for (const Child& c : g.kids) {
    const std::string mesh = MeshOf(c.actor);
    if (!mesh.empty()) fresh.push_back({mesh, c.rel, {c.ax[0], c.ax[1], c.ax[2]}});
  }
  if (fresh.empty()) return;
  list = fresh;
  std::ofstream f(PartsFile(), std::ios::trunc);
  f.precision(6);
  for (const auto& [cls, places] : g_partPlaces)
    for (const PartPlace& p : places)
      f << cls << ' ' << p.mesh << ' ' << p.rel.x << ' ' << p.rel.y << ' ' << p.rel.z << ' ' << p.ax[0].x << ' ' << p.ax[0].y << ' ' << p.ax[0].z << ' '
        << p.ax[1].x << ' ' << p.ax[1].y << ' ' << p.ax[1].z << ' ' << p.ax[2].x << ' ' << p.ax[2].y << ' ' << p.ax[2].z << '\n';
}
bool IsWeaponPart(uintptr_t o) {
  uintptr_t c = ue::ObjClass(o);
  for (int i = 0; c && i < 32; ++i, c = ue::Read<uintptr_t>(c + 0x28))
    if (ue::ObjName(c) == "EWeaponAttachment") return true;
  return false;
}
void RestoreParts(const GameGun& g) {
  LoadParts();
  static const int offWeapon = ue::OffsetOf("EWeaponAttachment", "Weapon"), offOwner = ue::OffsetOf("Actor", "Owner");
  static const uintptr_t setBase = ue::FindObject("SetBase", "Function", "Actor");
  const auto it = g_partPlaces.find(g.cls);
  Vec3 gx[3];
  int32_t gr[3];
  ReadRot(g.actor, gr), RotAxes(gr, gx);
  const Vec3 gl = ReadVec(g.actor, g_off.location);
  std::string done, missing;
  for (int i = 0, n = ue::ObjectCount(); i < n; ++i) {
    const uintptr_t o = ue::ObjectAt(i);
    if (!o || o == g.actor || ue::Read<uintptr_t>(o + g_off.base) == g.actor || !IsWeaponPart(o)) continue;
    const bool ours = (offWeapon >= 0 && ue::Read<uintptr_t>(o + offWeapon) == g.actor) || (offOwner >= 0 && ue::Read<uintptr_t>(o + offOwner) == g.actor);
    if (!ours || !ue::IsLive(o)) continue;
    const std::string mesh = MeshOf(o);
    const PartPlace* place = nullptr;
    if (it != g_partPlaces.end())
      for (const PartPlace& p : it->second)
        if (p.mesh == mesh) place = &p;
    if (!place) {
      missing += " " + ue::ObjName(o) + "(" + (mesh.empty() ? "-" : mesh) + ")";
      continue;
    }
    const Vec3 w = Add(gl, Add(Mul(gx[0], place->rel.x), Add(Mul(gx[1], place->rel.y), Mul(gx[2], place->rel.z))));
    Vec3 ax[3];
    for (int a = 0; a < 3; ++a) ax[a] = Add(Mul(gx[0], place->ax[a].x), Add(Mul(gx[1], place->ax[a].y), Mul(gx[2], place->ax[a].z)));
    int32_t rot[3];
    AxesRot(ax, rot);
    MoveActor(o, w);
    WriteRot(o, rot);
    if (setBase) {
      struct {
        uintptr_t base;
        float floor[3];
        uint8_t pad[16];
      } p{g.actor, {0, 0, 0}, {}};
      camera::CallFunction(o, setBase, &p);
    }
    done += " " + ue::ObjName(o) + "(" + mesh + (ue::Read<uintptr_t>(o + g_off.base) == g.actor ? "" : ", NOT based") + ")";
  }
  LOG_I("weapons", "%s parts after a load: put back%s; no place saved for%s", ue::ObjName(g.actor).c_str(), done.empty() ? " none" : done.c_str(),
        missing.empty() ? " none" : missing.c_str());
}

void Detach(GameGun& g) {
  if (g.out || !g.actor || !ue::IsLive(g.actor) || !ue::IsLive(g.pawn) || ue::Read<uintptr_t>(g.actor + g_off.base) != g.pawn) return;
  // 7d: the first time only (per level): later the game may have moved the gun onto his hand without its attachments,
  // and their offsets would come out wrong; the bone stays the holster one.
  if (g.kids.empty()) {
    g.bone = ue::Read<int32_t>(g.actor + g_off.attachBone);
    RecordKids(g);
    g.hiddenWas.clear();
    if (g_ro.hiddenWord >= 0) {
      g.hiddenWas.push_back({g.actor, ue::Read<uint32_t>(g.actor + g_ro.hiddenWord)});
      for (const Child& c : g.kids) g.hiddenWas.push_back({c.actor, ue::Read<uint32_t>(c.actor + g_ro.hiddenWord)});
    }
  }
  struct {
    uintptr_t attachment;
    uint32_t ret;
  } p{g.actor, 0};
  camera::CallFunction(g.pawn, g_off.detach, &p);
  g.out = true;
  LOG_I("weapons", "took %s off Sam (bone %s)", ue::ObjName(g.actor).c_str(), ue::NameOf(g.bone).c_str());
}

void Reattach(GameGun& g) {
  if (!g.out || !g.actor || !g.pawn || !ue::IsLive(g.actor) || !ue::IsLive(g.pawn)) return;
  struct {
    uintptr_t attachment;
    int32_t bone, dummy, channel, daSource, daTarget, daTransition;
    float relPos[3];
    int32_t relRot[3];
    uint32_t ret;
  } p{g.actor, g.bone, 0, 0, 0, 0, 0, {0, 0, 0}, {0, 0, 0}, 0};
  camera::CallFunction(g.pawn, g_off.attach, &p);
  g.out = false;
  for (const auto& [a, w] : g.hiddenWas)  // 6y: hidden again if it was (ForceVisible cleared it while in hand).
    if (ue::IsLive(a)) SetActorHidden(a, (w & g_ro.hiddenMask) != 0);
  g.settle = 90;  // 6v: "when I would grab a gun off and let go it would stay in place": its attachments were left where
                  // they were dropped; they are carried with it for a while after it's back on him.
  LOG_I("weapons", "put %s back on Sam (now based on %s)", ue::ObjName(g.actor).c_str(),
        ue::ObjName(ue::Read<uintptr_t>(g.actor + g_off.base)).c_str());
}

// Its attachments at their offsets in its frame (they don't follow a written Location by themselves).
void PlaceKids(const GameGun& g, const Vec3& loc, const int32_t rot[3]) {
  Vec3 gx[3];
  RotAxes(rot, gx);  // The axes as the engine will see them.
  for (const Child& c : g.kids) {
    if (!ue::IsLive(c.actor)) continue;
    if (g.mag != 0 && c.actor == MagActor(g)) continue;  // 6x: the magazine is out (falling, pouched or in a hand).
    MoveActor(c.actor, Add(Add(Add(loc, Mul(gx[0], c.rel.x)), Mul(gx[1], c.rel.y)), Mul(gx[2], c.rel.z)));
    Vec3 cx[3];
    for (int k = 0; k < 3; ++k) cx[k] = Add(Add(Mul(gx[0], c.ax[k].x), Mul(gx[1], c.ax[k].y)), Mul(gx[2], c.ax[k].z));
    int32_t cr[3];
    AxesRot(cx, cr);
    WriteRot(c.actor, cr);
  }
}

// The gun at a tracking-space pose (barrel along -Z, top +Y), in the world.
// The game rotator for a gun-model frame turned like `q` (tracking space) at `t` - the model axes as for the guns.
bool GunRot(const Quat& q, const Vec3& t, int32_t rot[3]) {
  auto cfg = mod::Cfg();
  Vec3 a, bf, bu;
  const Vec3 tf = Add(t, xrmath::Rotate(q, {0, 0, -0.1})), tu = Add(t, xrmath::Rotate(q, {0, 0.1, 0}));
  if (!camera::TrackingToWorld(t, a) || !camera::TrackingToWorld(tf, bf) || !camera::TrackingToWorld(tu, bu)) return false;
  const Vec3 F = xrmath::Normalize(xrmath::Sub(bf, a));
  Vec3 U = xrmath::Normalize(xrmath::Sub(bu, a));
  U = xrmath::Normalize(xrmath::Sub(U, Mul(F, xrmath::Dot(U, F))));
  auto axis = [](const std::string& s) -> int { return s == "x" ? 1 : s == "-x" ? -1 : s == "y" ? 2 : s == "-y" ? -2 : s == "z" ? 3 : -3; };
  const int fa = axis(cfg->GetEnum("weapons.model_forward_axis", "x")), ua = axis(cfg->GetEnum("weapons.model_up_axis", "z"));
  Vec3 ax[3] = {{0, 0, 0}, {0, 0, 0}, {0, 0, 0}};
  ax[std::abs(fa) - 1] = Mul(F, fa > 0 ? 1 : -1);
  ax[std::abs(ua) - 1] = Mul(U, ua > 0 ? 1 : -1);
  const int third = 6 - std::abs(fa) - std::abs(ua);
  if (third >= 1 && third <= 3)
    ax[third - 1] = third == 1 ? xrmath::Cross(ax[1], ax[2]) : third == 2 ? xrmath::Cross(ax[2], ax[0]) : xrmath::Cross(ax[0], ax[1]);
  AxesRot(ax, rot);
  return true;
}

void PlaceGameGun(GameGun& g, const Quat& q, const Vec3& t, Vec3* muzzle = nullptr, Vec3* barrel = nullptr) {
  auto cfg = mod::Cfg();
  Vec3 a, bf, bu;
  const Vec3 tf = Add(t, xrmath::Rotate(q, {0, 0, -0.1})), tu = Add(t, xrmath::Rotate(q, {0, 0.1, 0}));
  if (!camera::TrackingToWorld(t, a) || !camera::TrackingToWorld(tf, bf) || !camera::TrackingToWorld(tu, bu)) return;
  const Vec3 F = xrmath::Normalize(xrmath::Sub(bf, a));
  Vec3 U = xrmath::Normalize(xrmath::Sub(bu, a));
  U = xrmath::Normalize(xrmath::Sub(U, Mul(F, xrmath::Dot(U, F))));
  auto axis = [](const std::string& s) -> int { return s == "x" ? 1 : s == "-x" ? -1 : s == "y" ? 2 : s == "-y" ? -2 : s == "z" ? 3 : -3; };
  const int fa = axis(cfg->GetEnum("weapons.model_forward_axis", "x")), ua = axis(cfg->GetEnum("weapons.model_up_axis", "z"));
  Vec3 ax[3] = {{0, 0, 0}, {0, 0, 0}, {0, 0, 0}};
  ax[std::abs(fa) - 1] = Mul(F, fa > 0 ? 1 : -1);
  ax[std::abs(ua) - 1] = Mul(U, ua > 0 ? 1 : -1);
  const int third = 6 - std::abs(fa) - std::abs(ua);
  if (third >= 1 && third <= 3)
    ax[third - 1] = third == 1 ? xrmath::Cross(ax[1], ax[2]) : third == 2 ? xrmath::Cross(ax[2], ax[0]) : xrmath::Cross(ax[0], ax[1]);
  // The model's own origin isn't its grip: shifted in the hand's frame (cm, live).
  const Vec3 R = xrmath::Cross(U, F);
  const double back = cfg->GetFloat("weapons.game_back_cm", 0), up = cfg->GetFloat("weapons.game_up_cm", 0),
               right = cfg->GetFloat("weapons.game_right_cm", 0);
  const Vec3 loc = Add(Add(Add(a, Mul(F, -back)), Mul(U, up)), Mul(R, right));
  int32_t rot[3];
  AxesRot(ax, rot);
  MoveActor(g.actor, loc);
  WriteRot(g.actor, rot);
  PlaceKids(g, loc, rot);
  camera::FollowView(g.actor);  // 7z.
  for (const Child& c : g.kids)
    if (ue::IsLive(c.actor) && !(g.mag != 0 && c.actor == MagActor(g))) camera::FollowView(c.actor);
  if (muzzle && barrel) {  // 6x: EWeapon.MuzzleOffset is in the gun's own frame.
    Vec3 gx[3];
    RotAxes(rot, gx);
    const Vec3 mo = g_ro.muzzle >= 0 ? ReadVec(g.actor, g_ro.muzzle) : Vec3{0, 0, 0};
    *muzzle = Add(Add(Add(loc, Mul(gx[0], mo.x)), Mul(gx[1], mo.y)), Mul(gx[2], mo.z));
    *barrel = F;
  }
}

// 7d (user: "When I draw the rifle I still have to hit left trigger to enter a fire mode, make it so whatever gun I grab
// the right trigger fires (the pistol wouldn't fire at all even with left trigger pressed)"). The game fires its
// EPlayerController.ActiveGun, and only once drawn - Scope enters s_FirstPersonTargeting, whose BeginState draws it.
// Its own pick was the SC-20K, so the pistol in the hand never fired. Recon (udump UDUMP_FUNCS):
// EPlayerController.ChangeHandObject(Obj, bSheathItem) swaps the hand item between MainGun and HandGun (it calls
// SelectWeapon / CheckHandObject). So: a gun in the hand is made the game's own, and drawn with a Scope tap; letting
// go of every gun taps Scope again to put it away (only if the mod drew it).
std::atomic<bool> g_armed{false};
int ParamOffset(uintptr_t fn, const char* name) {
  for (int i = 0, n = ue::ObjectCount(); i < n; ++i) {
    const uintptr_t o = ue::ObjectAt(i);
    if (o && ue::ObjOuter(o) == fn && ue::ObjName(o) == name) return ue::PropertyOffset(o);
  }
  return -1;
}
void ArmGame(uintptr_t controller) {
  static int activeGun = -2, objParm = -1;
  static uintptr_t change = 0;
  static DWORD nextTry = 0;
  static int changeTries = 0, scopeTries = 0;  // Given up after a few (logged), until the guns are put away.
  if (activeGun == -2) {
    activeGun = ue::OffsetOf("EPlayerController", "ActiveGun");
    change = ue::FindObject("ChangeHandObject", "Function", "EPlayerController");
    objParm = change ? ParamOffset(change, "Obj") : -1;
    LOG_I("weapons", "game weapon: ActiveGun +0x%X, ChangeHandObject %s (Obj at +%d)", activeGun, change ? "ok" : "MISSING", objParm);
  }
  if (activeGun < 0 || !mod::Cfg()->GetBool("weapons.auto_draw", true)) return;
  const uintptr_t stateNode = ue::Read<uintptr_t>(ue::Read<uintptr_t>(controller + 0xC) + 0x1C);
  const std::string state = stateNode ? ue::ObjName(stateNode) : "";
  // 8i (user: "bullets wouldn't fire from the gun" after using the candle with the other hand): each interaction lowered
  // and raised the gun, and the raises counted towards the 3 tries - the reset (raised) was only seen after the 0.9 s
  // wait, by which time the next interaction had lowered it again. Three candle grabs used them up: the gun stayed down
  // and the trigger fired nothing. Raised is now seen every tick, and the end of a lowering gives the tries back.
  static bool wasLowered = false;
  const bool lowered = GetTickCount() < g_lowerUntil;
  if (state.find("Targeting") != std::string::npos && !lowered) scopeTries = 0;
  if (wasLowered && !lowered) scopeTries = 0, nextTry = 0;
  wasLowered = lowered;
  if (GetTickCount() < nextTry) return;
  int held = kNone;
  for (int k : {1, 0})  // The right hand's gun first.
    if (held == kNone && g_held[k] != kNone) held = g_held[k];
  if (held != kNone) {
    const uintptr_t gun = g_games[held].actor;
    if (!gun || !ue::IsLive(gun)) return;
    // 9b: the other hand took something up (a bottle, a can): the game holds that now - the gun isn't given back to it
    // (that would drop the item) until it's thrown or let go; the gun stays in the mod's hand meanwhile.
    if (throwing::Busy()) return;
    // 8b (user: "when holding a gun with right hand the left hand couldn't interact with interactable items"): the game
    // takes no Interaction while aiming, so for an interaction the aim is lowered (touch asks) and raised again after.
    if (lowered) {
      if (state.find("Targeting") != std::string::npos) buttons::Tap("scope"), nextTry = GetTickCount() + 400;
      return;
    }
    if (ue::Read<uintptr_t>(controller + activeGun) != gun) {
      // 8i: the game took the gun back (an interaction put it away): it's offered again, a few times, every 3 s.
      static DWORD gaveUpAt = 0;
      if (changeTries >= 4 && GetTickCount() - gaveUpAt > 3000) changeTries = 0;
      if (!change || objParm < 0 || changeTries >= 4) return;
      if (changeTries == 3) gaveUpAt = GetTickCount();
      if (++changeTries == 4) LOG_W("weapons", "the game won't take %s as its weapon; giving up until put away", ue::ObjName(gun).c_str());
      alignas(8) uint8_t parms[32] = {};
      *reinterpret_cast<uintptr_t*>(parms + objParm) = gun;
      camera::CallFunction(controller, change, parms);
      nextTry = GetTickCount() + 400;
      LOG_I("weapons", "game weapon -> %s (now %s, state %s)", ue::ObjName(gun).c_str(),
            ue::ObjName(ue::Read<uintptr_t>(controller + activeGun)).c_str(), state.c_str());
      return;
    }
    if (state.find("Targeting") != std::string::npos) scopeTries = 0;  // Raised: later drops (a ladder...) get 3 more tries.
    // 7h: once a session, 2 s after a gun is first raised, every draw of two frames is logged (finding the reticle's).
    static DWORD raisedAt = 0;
    static bool hudLogged = false;
    if (!hudLogged && state.find("Targeting") != std::string::npos) {
      if (!raisedAt) raisedAt = GetTickCount();
      if (GetTickCount() - raisedAt > 2000) hudLogged = true, meshcap::RequestDrawLog();
    }
    // 7p (user: "For hanging on pipes with the gun out ... let the player still keep the normal movement with the hand that
    // isn't holding the gun"): not raised on a pipe (the game's s_HOHTargeting holds him still); fired by the mod instead.
    // 8l: holding a guard, the pistol is raised the same way (Scope: the game's s_GrabTargeting, Fire shoots from there).
    if ((state == "s_PlayerWalking" || (state == "s_Grab" && held == kPistol)) && scopeTries < 3) {
      ++scopeTries;
      buttons::Tap("scope");
      g_armed = true;
      nextTry = GetTickCount() + 900;
      LOG_I("weapons", "drawing the game's %s (Scope)", ue::ObjName(gun).c_str());
    }
  } else {
    changeTries = scopeTries = 0;
  }
  // 7r (user: "my movement speed became very slow and my right finger would fire the gun even though I wasn't holding
  // it"): the pistol drawn and put back within 0.7 s - the one Scope tap landed mid-draw and was ignored, and the game
  // stayed in its aiming state (slow walk, the trigger firing) for over a minute. Now with no gun in hand the game's
  // aiming state is left by Scope taps 0.9 s apart (five at most) until it has really gone.
  static int awayTries = 0;
  if (held == kNone && (g_armed || state == "s_FirstPersonTargeting")) {
    if (state.find("Targeting") != std::string::npos && awayTries < 5) {
      ++awayTries;
      buttons::Tap("scope");
      nextTry = GetTickCount() + 900;
      LOG_I("weapons", "guns put away: the game's weapon too (Scope, try %d)", awayTries);
    } else if (state.find("Targeting") == std::string::npos) {
      g_armed = false, awayTries = 0;
    }
  } else {
    awayTries = 0;
  }
}

// 7c diagnostics, every few seconds while a gun is out: its flags, and whether the renderer has drawn it lately
// (Actor.LastRenderTime against the level clock) - so a log tells hidden / culled / not drawn apart.
void LogVisibility(const GameGun& g, const char* where) {
  static DWORD last[3] = {};
  const int slot = static_cast<int>(&g - g_games);
  if (GetTickCount() - last[slot] < 3000) return;
  last[slot] = GetTickCount();
  static const int lastRender = ue::OffsetOf("Actor", "LastRenderTime"), drawType = ue::OffsetOf("Actor", "DrawType"),
                   clock = ue::OffsetOf("LevelInfo", "TimeSeconds");
  const uintptr_t level = g_off.level >= 0 ? ue::Read<uintptr_t>(g.actor + g_off.level) : 0;
  const float now = level && clock >= 0 ? ue::Read<float>(level + clock) : -1.f;
  const float drawn = lastRender >= 0 ? ue::Read<float>(g.actor + lastRender) : -1.f;
  const uint32_t w = g_ro.hiddenWord >= 0 ? ue::Read<uint32_t>(g.actor + g_ro.hiddenWord) : 0;
  const Vec3 at = ReadVec(g.actor, g_off.location);
  LOG_I("weapons", "%s %s: hidden %d, draw type %d, last drawn %.2f s ago, at (%.0f, %.0f, %.0f), engine moves failed %d",
        ue::ObjName(g.actor).c_str(), where, (w & g_ro.hiddenMask) != 0 ? 1 : 0, drawType >= 0 ? int(ue::Read<uint8_t>(g.actor + drawType)) : -1,
        now >= 0 && drawn >= 0 ? double(now - drawn) : -1.0, at.x, at.y, at.z, g_moveFails.load());
}

// 7e: where Sam holds the SC-20K's front - its foregrip attachment, just placed - in the held gun's frame.
void MeasureForegrip(const GameGun& g, const Quat& q, const Vec3& t) {
  for (const Child& c : g.kids) {
    if (!ue::IsLive(c.actor) || ue::ObjName(ue::ObjClass(c.actor)).find("Foregrip") == std::string::npos) continue;
    Vec3 at;
    if (!camera::WorldToTracking(ReadVec(c.actor, g_off.location), at)) return;
    const Vec3 local = xrmath::Rotate(xrmath::Conjugate(q), xrmath::Sub(at, t));
    g_fgLocal[0] = float(local.x), g_fgLocal[1] = float(local.y), g_fgLocal[2] = float(local.z);
    if (!g_fgValid.exchange(true))
      LOG_I("weapons", "SC-20K foregrip %s at (%.1f, %.1f, %.1f) cm in the gun's frame (x right, y up, z back)",
            ue::ObjName(c.actor).c_str(), local.x * 100, local.y * 100, local.z * 100);
    return;
  }
}


// 7g (user: "ditch the red dot sight. Instead have a laser that goes where your bullet will be and have it be red but
// splinter cell has a mechanic where your first shot if you stand still is super accurate. Have it go green when it's
// the most accurate shot you can make"). Each tick with a gun in hand the barrel line is traced through the level
// (Actor.Trace on Sam, so he isn't hit himself) from the muzzle; the render thread draws the beam from the muzzle (kept
// in the held gun's frame, so it stays on the gun at headset rate) to the hit. Green: EWeapon.Accuracy (the spread now,
// grown by moving and firing) back down at AccuracyBase (the gun's best).
std::atomic<float> g_laserLocal[3] = {0.f, 0.f, 0.f};  // The muzzle in the held gun's frame (m).
std::atomic<float> g_laserLen{0.f};                     // Muzzle to the hit (m).
std::atomic<int> g_laserGun{kNone};
std::atomic<bool> g_laserGreen{false};
struct TraceFn {
  bool tried = false;
  uintptr_t fn = 0;
  int hit = -1, end = -1, start = -1, ret = -1, accuracy = -1, base = -1, desired = -1, real = -1;
} g_trace;
// 8f (user: "trying to shoot a light source but even though my laser was pointing at it the bullet almost never seemed to
// hit it"): the log had every shot fly on 160 m past the tent's lamp - the laser stops on the lamp's housing (a static
// mesh bullets pass through), and the game's shootable lights (EGameplayObjectLight and its subclasses) don't stop the
// laser's trace. So the shootable lights near the laser are known (refreshed every 2 s), and when the barrel points at
// one (within weapons.light_snap_deg, or 8 units of it, short of where the laser stops) the laser ends there and the
// shot goes to its middle without spread.
bool g_aimOnLight = false;
struct ShootableLights {
  DWORD at = 0;
  int superOff = -2;  // UStruct.SuperField (found: the offset where EGameplayObjectLight's parent is EGameplayObject).
  uintptr_t cls = 0;
  std::vector<uintptr_t> list;
  std::unordered_map<uintptr_t, bool> classes;  // Class -> is a shootable light (cache).
} g_lights;
bool IsLightClass(uintptr_t c) {
  if (const auto it = g_lights.classes.find(c); it != g_lights.classes.end()) return it->second;
  bool yes = false;
  for (uintptr_t k = c, n = 0; k && n < 12; k = ue::Read<uintptr_t>(k + g_lights.superOff), ++n)
    if (k == g_lights.cls) yes = true;
  g_lights.classes[c] = yes;
  return yes;
}
void RefreshLights() {
  if (GetTickCount() - g_lights.at < 2000 && g_lights.at) return;
  g_lights.at = GetTickCount();
  if (!g_lights.cls || !ue::IsLive(g_lights.cls)) {
    g_lights.cls = ue::FindObject("EGameplayObjectLight", "Class"), g_lights.classes.clear();
    if (g_lights.cls && g_lights.superOff == -2) {
      g_lights.superOff = -1;
      for (int o = 0x20; o <= 0x40 && g_lights.superOff < 0; o += 4)
        if (ue::ObjName(ue::Read<uintptr_t>(g_lights.cls + o)) == "EGameplayObject") g_lights.superOff = o;
      LOG_I("weapons", "shootable lights: class %s, parent link +0x%X", g_lights.cls ? "found" : "MISSING", g_lights.superOff);
    }
  }
  g_lights.list.clear();
  if (!g_lights.cls || g_lights.superOff < 0) return;
  for (int i = 0, n = ue::ObjectCount(); i < n && g_lights.list.size() < 512; ++i) {
    const uintptr_t o = ue::ObjectAt(i);
    if (o && IsLightClass(ue::ObjClass(o))) g_lights.list.push_back(o);
  }
}
// The shootable light the barrel points at, nearest the line, before 'stopAt' units along it (0 if none).
uintptr_t LightOnLine(const Vec3& muzzle, const Vec3& barrel, double stopAt) {
  RefreshLights();
  const double tanA = std::tan(mod::Cfg()->GetFloat("weapons.light_snap_deg", 1.5) * xrmath::kPi / 180.0);
  uintptr_t best = 0;
  double bestScore = 1.0;
  for (uintptr_t l : g_lights.list) {
    if (!ue::IsLive(l) || g_off.location < 0) continue;
    const Vec3 v = xrmath::Sub(ReadVec(l, g_off.location), muzzle);
    const double along = v.x * barrel.x + v.y * barrel.y + v.z * barrel.z;
    if (along < 20 || along > stopAt + 60) continue;
    const double perp = xrmath::Length(xrmath::Sub(v, Mul(barrel, along)));
    const double score = perp / std::max(8.0, along * tanA);
    if (score < bestScore) bestScore = score, best = l;
  }
  return best;
}

// 9c: models the laser goes through, by name (their actor's StaticMesh, else the actor's class): ones the bullets were
// seen to pass through (NoteSeeThrough), kept in SCCTVR\laser_see_through.txt, one per line.
std::vector<std::string> g_seeThrough;
bool g_seeThroughLoaded = false;
std::wstring SeeThroughPath() { return mod::DataDir() + L"\\laser_see_through.txt"; }
std::string SeeThroughKey(uintptr_t a) {
  static const int offMesh = ue::OffsetOf("Actor", "StaticMesh");
  const uintptr_t mesh = offMesh >= 0 ? ue::Read<uintptr_t>(a + offMesh) : 0;
  return mesh && ue::IsLive(mesh) ? ue::ObjPath(mesh) : "class " + ue::ObjName(ue::ObjClass(a));
}
void LoadSeeThrough() {
  if (g_seeThroughLoaded) return;
  g_seeThroughLoaded = true;
  FILE* f = nullptr;
  if (_wfopen_s(&f, SeeThroughPath().c_str(), L"rb") || !f) return;
  char line[512];
  while (fgets(line, sizeof line, f)) {
    std::string s = line;
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    if (!s.empty()) g_seeThrough.push_back(s);
  }
  fclose(f);
  LOG_I("weapons", "laser: %zu model(s) it goes through (laser_see_through.txt)", g_seeThrough.size());
}
bool SeeThrough(uintptr_t a) {
  LoadSeeThrough();
  if (g_seeThrough.empty()) return false;
  const std::string k = SeeThroughKey(a);
  return std::find(g_seeThrough.begin(), g_seeThrough.end(), k) != g_seeThrough.end();
}
void NoteSeeThrough(uintptr_t a, double beyond) {
  const std::string c = ue::ObjName(ue::ObjClass(a)), n = ue::ObjName(a);
  if (c == "LevelInfo" || n.rfind("LevelInfo", 0) == 0 || c.find("Pawn") != std::string::npos || c.find("Soldier") != std::string::npos ||
      c.find("Sailor") != std::string::npos || SeeThrough(a))
    return;  // The level's own walls, people, and ones known already.
  static const int offMesh = ue::OffsetOf("Actor", "StaticMesh");
  if (offMesh < 0 || !ue::Read<uintptr_t>(a + offMesh)) return;  // Only static models (the stairs, rails, grates...).
  const std::string k = SeeThroughKey(a);
  // 9d (user: "the dot was aiming towards the guy but I don't think the bullets were hitting him"; the log: a courtyard
  // building and the ground were marked see-through by spread shots that simply landed off to the side and beyond): a model
  // counts only after weapons.see_through_shots (2) shots in a row went straight on through it (checked by the caller).
  static std::string pending;
  static int count = 0;
  count = pending == k ? count + 1 : 1, pending = k;
  if (count < static_cast<int>(mod::Cfg()->GetFloat("weapons.see_through_shots", 2))) {
    LOG_I("weapons", "laser: a shot went %.0f units straight past %s (%s) - %d of %d before the laser goes through it", beyond, n.c_str(), k.c_str(),
          count, static_cast<int>(mod::Cfg()->GetFloat("weapons.see_through_shots", 2)));
    return;
  }
  count = 0, pending.clear();
  g_seeThrough.push_back(k);
  if (FILE* f = nullptr; !_wfopen_s(&f, SeeThroughPath().c_str(), L"ab") && f) fprintf(f, "%s\n", k.c_str()), fclose(f);
  LOG_I("weapons", "laser: the shot went %.0f units past %s (%s) - the laser goes through that model from now on", beyond, n.c_str(), k.c_str());
}

void UpdateLaser(const GameGun& g, Gun gun, const Quat& q, const Vec3& t, const Vec3& muzzle, const Vec3& barrel) {
  if (!g_trace.tried) {
    g_trace.tried = true;
    g_trace.fn = ue::FindObject("Trace", "Function", "Actor");
    if (g_trace.fn)
      g_trace.hit = ParamOffset(g_trace.fn, "HitLocation"), g_trace.end = ParamOffset(g_trace.fn, "TraceEnd"),
      g_trace.start = ParamOffset(g_trace.fn, "TraceStart"), g_trace.ret = ParamOffset(g_trace.fn, "ReturnValue");
    g_trace.accuracy = ue::OffsetOf("EWeapon", "Accuracy"), g_trace.base = ue::OffsetOf("EWeapon", "AccuracyBase");
    g_trace.desired = ue::OffsetOf("EWeapon", "AccuracyDesired"), g_trace.real = ue::OffsetOf("EWeapon", "RealAccuracy");
    LOG_I("weapons", "laser: Actor.Trace %s (hit +%d, end +%d, start +%d, return +%d), EWeapon.Accuracy +%d, AccuracyBase +%d",
          g_trace.fn ? "ok" : "MISSING", g_trace.hit, g_trace.end, g_trace.start, g_trace.ret, g_trace.accuracy, g_trace.base);
    std::string params;  // 9c recon: all of Trace's parameters (a precise-collision flag would end the stair problem).
    for (int i = 0, n = ue::ObjectCount(); g_trace.fn && i < n; ++i)
      if (const uintptr_t p = ue::ObjectAt(i); p && ue::ObjOuter(p) == g_trace.fn)
        params += " " + ue::ObjName(p) + ":" + ue::ObjName(ue::ObjClass(p)) + "+" + std::to_string(ue::PropertyOffset(p));
    LOG_I("weapons", "laser: Actor.Trace parameters:%s", params.c_str());
  }
  auto cfg = mod::Cfg();
  const double range = cfg->GetFloat("weapons.laser_range_m", 60.0) * 100.0;  // About 1 unit per cm.
  Vec3 end = Add(muzzle, Mul(barrel, range));
  uintptr_t hitActor = 0;
  // 7y (user: "some items that have an invisible wall that is blocking the laser"): the log named them - collision-only
  // meshes (CM_..._COL), blocking volumes, hidden actors. The trace goes on through those (up to 4 of them).
  auto invisible = [](uintptr_t a) {
    if (!a || !ue::IsLive(a)) return false;
    const std::string n = ue::ObjName(a), c = ue::ObjName(ue::ObjClass(a));
    if (c == "LevelInfo" || n.rfind("LevelInfo", 0) == 0) return false;  // 7z: the level's own geometry (hidden, but solid).
    if (n.find("_COL") != std::string::npos || c.find("Volume") != std::string::npos) return true;
    if (SeeThrough(a)) return true;  // 9c: a model the bullets go through.
    return g_ro.hiddenWord >= 0 && (ue::Read<uint32_t>(a + g_ro.hiddenWord) & g_ro.hiddenMask) != 0;
  };
  if (g_trace.fn && g_trace.hit >= 0 && g_trace.end >= 0 && g_trace.start >= 0 && ue::IsLive(g.pawn)) {
    const Vec3 farEnd = end;
    Vec3 from = muzzle;
    for (int pass = 0; pass < 5; ++pass) {
      alignas(8) uint8_t parms[256] = {};
      auto put = [&](int off, const Vec3& v) {
        const float f[3] = {float(v.x), float(v.y), float(v.z)};
        memcpy(parms + off, f, sizeof f);
      };
      put(g_trace.end, farEnd), put(g_trace.start, from);
      hitActor = 0;
      if (!camera::CallFunction(g.pawn, g_trace.fn, parms)) break;
      float h[3];
      memcpy(h, parms + g_trace.hit, sizeof h);
      if (g_trace.ret >= 0) memcpy(&hitActor, parms + g_trace.ret, sizeof hitActor);
      if (!hitActor && h[0] == 0 && h[1] == 0 && h[2] == 0) {
        end = farEnd;
        break;
      }
      end = {h[0], h[1], h[2]};
      if (!invisible(hitActor)) break;
      static int skipped = 0;
      if (skipped++ < 10) LOG_I("weapons", "laser passes through %s (invisible collision)", ue::ObjName(hitActor).c_str());
      from = Add(end, Mul(barrel, 2.0));
      end = farEnd;
    }
  }
  // 7h ("The green laser doesn't guarantee a hit"): the shot goes to the laser's spot, not just along the barrel (the
  // game fires from its own start point, off the muzzle in VR, so a parallel line missed what the laser was on).
  // A little past the surface, so a trace ending there still reaches it.
  Vec3 aimAt = Add(end, Mul(barrel, 30.0));
  g_aimOnLight = false;
  if (cfg->GetBool("weapons.light_snap", true)) {  // 8f: a shootable light on the line: the laser and the shot go to it.
    const double stopAt = xrmath::Length(xrmath::Sub(end, muzzle));
    if (const uintptr_t light = LightOnLine(muzzle, barrel, stopAt)) {
      const Vec3 lc = ReadVec(light, g_off.location), v = xrmath::Sub(lc, muzzle);
      end = Add(muzzle, Mul(barrel, v.x * barrel.x + v.y * barrel.y + v.z * barrel.z));
      aimAt = lc, hitActor = light, g_aimOnLight = true;
      static uintptr_t logged = 0;
      if (logged != light) logged = light, LOG_I("weapons", "laser on the shootable light %s (%s), %.1f m", ue::ObjName(light).c_str(),
                                                ue::ObjName(ue::ObjClass(light)).c_str(), xrmath::Length(v) / 100);
    }
  }
  if (g_controller && g_ro.target >= 0)
    g_aimPoint = aimAt, g_aimDir = barrel, g_aimValid = true, WriteVec(g_controller, g_ro.target, g_aimPoint);
  g_muzzleWorld = muzzle;
  g_laserHit = hitActor;
  Vec3 m, e;
  if (!camera::WorldToTracking(muzzle, m) || !camera::WorldToTracking(end, e)) return;
  const Vec3 local = xrmath::Rotate(xrmath::Conjugate(q), xrmath::Sub(m, t));
  g_laserLocal[0] = float(local.x), g_laserLocal[1] = float(local.y), g_laserLocal[2] = float(local.z);
  g_laserLen = float(xrmath::Length(xrmath::Sub(e, m)));
  const float acc = g_trace.accuracy >= 0 ? ue::Read<float>(g.actor + g_trace.accuracy) : 0.f,
              base = g_trace.base >= 0 ? ue::Read<float>(g.actor + g_trace.base) : 0.f;
  const bool green = g_trace.accuracy >= 0 && g_trace.base >= 0 && acc <= base + std::fabs(base) * cfg->GetFloat("weapons.laser_green_margin", 0.05) + 1e-4f;
  if (g_laserGreen.exchange(green) != green || g_laserGun != gun)
    LOG_I("weapons", "laser %s: accuracy %.3f (best %.3f, desired %.3f, real %.3f), %.1f m to %s", green ? "green" : "red", acc, base,
          g_trace.desired >= 0 ? ue::Read<float>(g.actor + g_trace.desired) : 0.f, g_trace.real >= 0 ? ue::Read<float>(g.actor + g_trace.real) : 0.f,
          g_laserLen.load(), hitActor ? ue::ObjName(hitActor).c_str() : "-");
  g_laserGun = gun;
}
// Game thread: a gun in hand follows it; the others go on the body's holsters (7c), or back on Sam.
void UpdateGameGuns(uintptr_t controller, double yaw) {
  if (!g_off.tried) {
    g_off.tried = true;
    g_off.pawn = ue::OffsetOf("Controller", "Pawn"), g_off.base = ue::OffsetOf("Actor", "Base");
    g_off.location = ue::OffsetOf("Actor", "Location"), g_off.rotation = ue::OffsetOf("Actor", "Rotation");
    g_off.attachBone = ue::OffsetOf("Actor", "AttachmentBone");
    g_off.level = ue::OffsetOf("Actor", "Level");
    g_off.attach = ue::FindObject("AttachToBone", "Function", "Actor"), g_off.detach = ue::FindObject("DetachFromBone", "Function", "Actor");
  }
  if (g_off.pawn < 0 || g_off.base < 0 || g_off.location < 0 || g_off.rotation < 0 || g_off.attachBone < 0 || !g_off.attach || !g_off.detach)
    return;
  ResolveReload();
  g_controller = controller;
  int laserGun = kNone;  // 7g: the laser shows only while a gun is in hand this tick.
  struct LaserOff { int& gun; ~LaserOff() { if (gun == kNone) g_laserGun = kNone; } } laserOff{laserGun};
  g_aimValid = false;
  if (g_pendingSound.name && --g_pendingSound.ticks <= 0) PlaySnd(g_pendingSound.actor, g_pendingSound.name), g_pendingSound = {};
  const uintptr_t pawn = ue::Read<uintptr_t>(controller + g_off.pawn);
  const bool use = mod::Cfg()->GetBool("weapons.game_models", true);
  for (Gun gun : {kPistol, kRifle}) {
    GameGun& g = g_games[gun];
    if (!pawn || !FindGameGun(g, pawn, g_off.level >= 0 ? ue::Read<uintptr_t>(pawn + g_off.level) : 0)) continue;
    // 7h: a magazine the game filled by itself (its reload, when the event skip didn't catch it) is emptied again.
    if (int32_t* am = Ammo(g.actor)) {
      if (g.clipActor != g.actor) g.clipActor = g.actor, g.clipWas = -1, g.heldSpare = 0;
      if (g.clipWas >= 0 && am[0] > g.clipWas && mod::Cfg()->GetBool("weapons.manual_reload", true)) {
        LOG_I("weapons", "%s: the game refilled the magazine by itself (%d -> %d): undone", gun == kRifle ? "SC-20K" : "pistol", g.clipWas, am[0]);
        am[0] = g.clipWas;
      }
      g.clipWas = am[0];
      if (am[0] == 0 && am[2] > 0 && mod::Cfg()->GetBool("weapons.manual_reload", true)) g.heldSpare += am[2], am[2] = 0;
    }
    // 7d: the game draws and sheathes its own weapon (Scope, below) by attaching it to Sam's hand or back again; the
    // gun is taken off him once more so it stays with the controller / the body holster.
    if (g.out && ue::Read<uintptr_t>(g.actor + g_off.base) == pawn) {
      g.out = false;
      LOG_I("weapons", "the game put %s on Sam again (bone %s): taken back", ue::ObjName(g.actor).c_str(),
            ue::NameOf(ue::Read<int32_t>(g.actor + g_off.attachBone)).c_str());
    }
    int hand = -1;
    for (int k = 0; k < 2; ++k)
      if (g_held[k] == gun) hand = k;
    if (!use || hand < 0) {
      if (g.mag != 0) {  // 6x: put away mid-reload: the magazine goes back in (the gun stays as empty as it was).
        SetActorHidden(MagActor(g), false);
        g.mag = 0, g.magHand = -1;
      }
      // 7c (user: "make the gun models ... visible on your body"): the gun sits where you reach for it - the pistol
      // on the hip, the SC-20K across the back - instead of on Sam's bones (his body isn't where yours is in VR).
      const xr::HeadPose& head = xr::Head();
      if (use && head.valid && mod::Cfg()->GetBool("weapons.holster_on_body", true)) {
        Detach(g);
        if (g.out) {
          Quat q;
          Vec3 t;
          HolsteredPose(gun, head.position, yaw, q, t);
          PlaceGameGun(g, q, t);
          ForceVisible(g);
          LogVisibility(g, "on the body");
        }
        continue;
      }
      Reattach(g);
      if (g.settle > 0 && ue::IsLive(g.actor)) {  // The engine moves the gun with his bone; its attachments follow it here.
        --g.settle;
        int32_t rot[3];
        ReadRot(g.actor, rot);
        PlaceKids(g, ReadVec(g.actor, g_off.location), rot);
      }
      continue;
    }
    Detach(g);
    const xr::HeadPose& grip = xr::Hand(hand).grip;
    const xr::HeadPose& aim = xr::Hand(hand).aim;
    if (!grip.valid || !aim.valid) continue;
    const int s = gun == kRifle && g_support == 1 - hand ? 1 - hand : -1;
    const Pose sup = s >= 0 ? FromXr(xr::Hand(s).grip) : Pose{};
    Quat q;
    Vec3 t;
    HeldPose(FromXr(grip), FromXr(aim), s >= 0 ? &sup : nullptr, q, t, gun, hand);
    if (g_adjust.gun == gun && !g_adjust.mag) q = g_adjust.q, t = g_adjust.t;  // 7n: frozen while its grip is adjusted.
    Vec3 muzzle, barrel;
    PlaceGameGun(g, q, t, &muzzle, &barrel);
    UpdateMagazine(g, gun, muzzle, barrel);
    if (gun == kRifle) MeasureForegrip(g, q, t);
    // 7z (user: "make it so the laser doesn't go all the way back to the hand and instead starts at the tip of the gun
    // models, make it the same with each gun"): the laser starts at the gun's muzzle flash (it sits at the barrel's
    // tip), plus weapons.laser_start_<gun>_cm along the barrel.
    Vec3 tip = muzzle;
    for (const Child& c : g.kids)
      if (ue::IsLive(c.actor) && ue::ObjName(ue::ObjClass(c.actor)).find("MuzzleFlash") != std::string::npos) {
        tip = ReadVec(c.actor, g_off.location);
        static bool logged[3] = {false, false, false};
        if (!logged[gun]) logged[gun] = true, LOG_I("weapons", "%s laser starts at its muzzle flash, %.0f units from the muzzle offset", GunKey(gun),
                                                    xrmath::Length(xrmath::Sub(tip, muzzle)));
        break;
      }
    // 8d (user: "the laser goes all the way to the hand ... I want it to start at the gun model"): the muzzle flash and the
    // gun's MuzzleOffset both sit at the grip (logged: 0 apart), so the start is moved out along the barrel to the tip.
    tip = Add(tip, Mul(barrel, mod::Cfg()->GetFloat(std::string("weapons.laser_start_") + GunKey(gun) + "_cm", gun == kRifle ? 45 : 26)));
    // 8f (user: "Video 3 shows visual artifacts with the rifle"): the game's firing effects (the muzzle flash mesh and the
    // emitter it spawns per shot, EWeapon.FireEffectInstance) came out at the grip, beside the face - big flat yellow
    // pieces flying across the view. They're put at the barrel's tip, facing along it, every tick.
    if (mod::Cfg()->GetBool("weapons.effects_at_tip", true) && g_off.location >= 0) {
      static const int fx = ue::OffsetOf("EWeapon", "FireEffectInstance");
      const int32_t along[3] = {xrmath::ToUnits(std::atan2(barrel.z, std::hypot(barrel.x, barrel.y))), xrmath::ToUnits(std::atan2(barrel.y, barrel.x)), 0};
      auto put = [&](uintptr_t a) {
        if (!ue::IsLive(a)) return;
        if (!throwing::ActorCollides(a)) WriteVec(a, g_off.location, tip);  // 9d (see throwing::ActorCollides).
        if (g_off.rotation >= 0) memcpy(reinterpret_cast<void*>(a + g_off.rotation), along, sizeof along);
      };
      for (const Child& c : g.kids)
        if (ue::IsLive(c.actor) && ue::ObjName(ue::ObjClass(c.actor)).find("MuzzleFlash") != std::string::npos) put(c.actor);
      if (fx >= 0) put(ue::Read<uintptr_t>(g.actor + fx));
    }
    UpdateLaser(g, gun, q, t, tip, barrel);
    laserGun = gun;
    ForceVisible(g);
    LogVisibility(g, "in hand");
    if (const int32_t* am = Ammo(g.actor)) g_ammoShown[gun][0] = am[0], g_ammoShown[gun][1] = Spares(g, am);
  }
}

}  // namespace

bool Holding(int hand) { return g_held[hand] != kNone || g_support == hand || g_games[kPistol].magHand == hand || g_games[kRifle].magHand == hand; }

// 7z (user: "when the off hand is used to stabilize the rifle lock the hand into a position that looks similar to this
// in the correct spot"): Sam's hand on the SC-20K's front sits on the front grip, turned with the gun as the hand was
// when it took hold (its turn against the gun is kept from that moment), so it stays put on the rifle.
xrmath::Quat g_supportRel[2];
bool g_supportRelValid[2] = {false, false};
// 8g (user: "a way I can just have hand repositioning for the stabilizing hand for the rifle instead of you guessing
// it"): while the rifle's grip is being adjusted (frozen) the other hand is free; gripping the gun's front with it when
// the adjustment is saved (X) stores where it is and how it's turned on the gun (weapons.support_*, the gun's frame),
// and from then on the support hand locks to exactly that.
struct SupportSaved {
  bool have = false;
  Quat q{0, 0, 0, 1};
  Vec3 t{};
} g_supportSaved;
bool SupportGripPose(int hand, Quat& q, Vec3& t) {
  if (hand < 0 || hand > 1 || g_support != hand || g_held[1 - hand] != kRifle || !mod::Cfg()->GetBool("weapons.support_hand_lock", true) ||
      (g_adjust.gun == kRifle && !g_adjust.mag)) {
    if (hand >= 0 && hand <= 1) g_supportRelValid[hand] = false;
    return false;
  }
  const int h = 1 - hand;
  const Pose grip = FromXr(xr::Hand(h).grip), aim = FromXr(xr::Hand(h).aim), sup = FromXr(xr::Hand(hand).grip);
  if (!grip.valid || !aim.valid || !sup.valid) return false;
  Quat gq;
  Vec3 gt;
  HeldPose(grip, aim, &sup, gq, gt, kRifle, h);
  auto cfg = mod::Cfg();
  // 8h (the desktop hand tool edits these live): read again whenever the settings are reloaded, not only once.
  static const void* readFrom = nullptr;
  if (readFrom != cfg.get()) {
    readFrom = cfg.get();
    g_supportSaved.have = false;
  }
  if (!g_supportSaved.have && cfg->GetFloat("weapons.support_saved", 0) > 0.5) {
    const Quat sq{cfg->GetFloat("weapons.support_qx", 0), cfg->GetFloat("weapons.support_qy", 0), cfg->GetFloat("weapons.support_qz", 0), cfg->GetFloat("weapons.support_qw", 1)};
    const double n = std::sqrt(sq.x * sq.x + sq.y * sq.y + sq.z * sq.z + sq.w * sq.w);
    if (n > 1e-6)
      g_supportSaved = {true, {sq.x / n, sq.y / n, sq.z / n, sq.w / n},
                        {cfg->GetFloat("weapons.support_x", 0) / 100, cfg->GetFloat("weapons.support_y", 0) / 100, cfg->GetFloat("weapons.support_z", 0) / 100}};
  }
  if (g_supportSaved.have) {
    q = xrmath::Mul(gq, g_supportSaved.q), t = Add(gt, xrmath::Rotate(gq, g_supportSaved.t));
    g_supportRelValid[hand] = true;
    return true;
  }
  // 8d (user: "the hand grabbing the rifle to stabilize is working but the hand placement is wrong"): the front grip as
  // the gun model has it - not moved by weapons.foregrip_*_cm (saved long ago by the grip adjustment with the hand
  // under the gun: 26 cm back, 12 down, which put the cradle at the trigger guard).
  t = g_fgValid ? Add(gt, xrmath::Rotate(gq, {g_fgLocal[0], g_fgLocal[1], g_fgLocal[2]})) : ForegripWorld(gq, gt);
  if (!cfg->GetBool("weapons.support_photo_pose", true)) {  // The turn the hand had when it took hold.
    if (!g_supportRelValid[hand]) g_supportRel[hand] = xrmath::Mul(xrmath::Conjugate(gq), sup.orientation), g_supportRelValid[hand] = true;
    q = xrmath::Mul(gq, g_supportRel[hand]);
    return true;
  }
  // 7z (user: "match the photo"): the hand cradles the front from below - palm up into the gun, the forearm coming in
  // from the lower outside angled forward (weapons.support_angle_deg from straight across), wrist back toward you, thumb
  // forward along the near side, fingers under and up the far side; a little below the barrel line
  // (weapons.support_down_cm) so the gun rests in the palm. In the gun's frame (barrel -Z, top +Y, right +X), as the
  // controller's grip axes: -Z out of the fist along the forearm, +Y the thumb side, X the palm's normal (+X out of the
  // left palm, -X out of the right).
  const double a = cfg->GetFloat("weapons.support_angle_deg", 50) * xrmath::kPi / 180, sa = std::sin(a), ca = std::cos(a);
  const bool left = hand == 0;
  const Vec3 X = left ? Vec3{0, 1, 0} : Vec3{0, -1, 0};
  const Vec3 Z = left ? Vec3{-ca, 0, sa} : Vec3{ca, 0, sa};  // -Z: right/left and forward.
  const Vec3 Y = xrmath::Cross(Z, X);                          // Thumb: forward along the near side.
  q = xrmath::Mul(gq, FromBasis(X, Y, Z));
  // The grip pose is the fist's middle; a cradling palm is ~4 cm below that, so the fist's middle goes about at the
  // front grip's line for the palm to touch its underside (weapons.support_down_cm, + = lower), and back along the
  // forearm by weapons.support_back_cm so the palm, not the knuckles, is under it.
  const Vec3 fwd = Mul(Z, -1);  // Along the forearm, towards the fingers (gun frame).
  const double down = cfg->GetFloat("weapons.support_down_cm", 4) / 100, back = cfg->GetFloat("weapons.support_back_cm", 0) / 100;
  // 8f (user: "the stabilizer hand on the rifle is still wrong"; the log: the front grip point 40 cm ahead of the trigger
  // hand, past the SC-20K's front - the video had the hand floating off its muzzle end): moved back along the barrel
  // toward the stock by weapons.support_toward_stock_cm (the foregrip attachment's origin isn't where it's held).
  const double toStock = cfg->GetFloat("weapons.support_toward_stock_cm", 16) / 100;
  t = Add(t, xrmath::Rotate(gq, {-fwd.x * back, -down, -fwd.z * back + toStock}));
  // 7z (user: "the hand is completely off the gun when trying to stabilize"; the log: the hand took hold 13-14 cm from
  // the mod's idea of the front grip): the hand stays where your hand took hold of the rifle (in the gun's frame), so
  // it's on the front you see and reached for (weapons.support_at_hand; off: the front grip point above).
  static Vec3 heldAt[2];
  if (!g_supportRelValid[hand]) heldAt[hand] = xrmath::Rotate(xrmath::Conjugate(gq), xrmath::Sub(sup.position, gt));
  if (cfg->GetBool("weapons.support_at_hand", false)) t = Add(gt, xrmath::Rotate(gq, heldAt[hand]));
  static bool logged[2] = {false, false};
  if (!g_supportRelValid[hand]) logged[hand] = false;
  g_supportRelValid[hand] = true;
  if (!logged[hand]) {
    logged[hand] = true;
    LOG_I("weapons", "support hand locked: its grip point %.0f cm from the trigger hand, %.0f cm from where the controller is", xrmath::Length(xrmath::Sub(t, gt)) * 100,
          xrmath::Length(xrmath::Sub(t, sup.position)) * 100);
  }
  return true;
}

// 9b: each tick (game thread), the trigger hand's two-hand turn: the one-handed gun (as the hand editor placed it, from
// the hand with its comfort offset) turned about the hand's grip point by the least turn that lays the line from the grip
// to where the front hand holds it onto the line to the front controller. Off while the grip is being adjusted (the hand
// is frozen as you saw it) and with weapons.two_hand_keep_grip off (the gun steered inside the hand, as before).
// 9b (user: "the rifle aiming doesn't give total free aim still, allow me to rotate the gun with 0 restraints"): by
// default the front hand only holds the rifle - the gun goes exactly where the trigger hand points and the front hand rides
// on its grip (sam_hands: SupportGripPose). weapons.two_hand_steer turns steering by the front hand back on; then (user:
// "I want ... the gun not to move as much when snapped to") the turn is taken from where the front controller was when it
// took hold - the line to it then is the gun's "front" from then on - so taking hold moves the gun not at all, and only
// moving the front hand after steers it.
void UpdateTwoHandSwing() {
  static bool was[2] = {false, false};
  static Vec3 frontLocal[2];
  const bool steer = mod::Cfg()->GetBool("weapons.two_hand_steer", true);
  for (int h = 0; h < 2; ++h) {
    const int s = 1 - h;
    bool on = false;
    if (steer && g_held[h] == kRifle && g_support == s && KeepGripTwoHanded() && !(g_adjust.gun == kRifle && !g_adjust.mag) &&
        !body::HandAdjusting()) {
      const xr::HandPoses& hp = xr::HandNoSwing(h);
      const xr::HeadPose& sup = xr::RawHand(s).grip;
      if (hp.grip.valid && sup.valid) {
        if (!was[h]) {  // Just took hold: the front controller's direction now, in the trigger grip's frame.
          const Vec3 a = xrmath::Sub(sup.position, hp.grip.position);
          if (xrmath::Length(a) > 0.03) frontLocal[h] = xrmath::Rotate(xrmath::Conjugate(hp.grip.orientation), a), was[h] = true;
        }
        if (was[h]) xr::SetHandSwing(h, true, frontLocal[h], s), on = true;
      }
    }
    if (!on) xr::SetHandSwing(h, false), was[h] = false;
  }
}

HandJob JobOf(int hand) {
  if (hand < 0 || hand > 1) return kJobNone;
  if (g_held[hand] == kPistol) return kJobPistol;
  if (g_held[hand] == kRifle) return kJobRifle;
  if (g_support == hand) return kJobFront;
  if (g_games[kPistol].magHand == hand || g_games[kRifle].magHand == hand) return kJobMag;
  if (hand == input::kRight && takedown::KnifeDrawn()) return kJobKnife;
  return kJobNone;
}
float SavedCurl(HandJob job) {
  return job > kJobNone && job < kJobCount ? static_cast<float>(mod::Cfg()->GetFloat(std::string("body.curl_") + kJobNames[job], -1)) : -1.f;
}
float JobCurl(int hand) {
  const HandJob job = JobOf(hand);
  if (job == kJobNone) return -1;
  const float live = g_liveCurl[job];
  return live >= 0 ? live : SavedCurl(job);
}
float JobFinger(int hand, int finger) {
  const HandJob job = JobOf(hand);
  if (job == kJobNone || finger < 0 || finger > 3) return -1;
  static const std::string* keys = [] {
    static std::string k[kJobCount][4];
    const char* const fingers[4] = {"thumb", "index", "middle", "ring"};
    for (int j = 1; j < kJobCount; ++j)
      for (int f = 0; f < 4; ++f) k[j][f] = std::string("body.finger_") + kJobNames[j] + "_" + fingers[f];
    return &k[0][0];
  }();
  const double v = mod::Cfg()->GetFloat(keys[job * 4 + finger], -1);
  return v < 0 ? -1.f : static_cast<float>(std::min(v, 1.0));
}
void CurlStick(int hand, HandJob job) {
  if (hand < 0 || hand > 1 || job <= kJobNone || job >= kJobCount) return;
  input::HandControls hc[2];
  xr::Controls(hc);
  const DWORD now = GetTickCount();
  const double dt = now - g_curlStickAt[hand] < 200 ? (now - g_curlStickAt[hand]) / 1000.0 : 0.0;
  g_curlStickAt[hand] = now;
  const float y = hc[hand].stickY;
  if (std::fabs(y) < 0.25f || dt <= 0) return;
  float c = g_liveCurl[job];
  if (c < 0) c = SavedCurl(job);
  if (c < 0) c = body::ShowingSam() ? 1.0f : kJobDefault[job];  // From the hand as it looks now.
  // Up opens, down closes: the whole range in about 1.5 s at full push.
  c = std::clamp(static_cast<float>(c - y * dt / 1.5), 0.f, 1.f);
  g_liveCurl[job] = c;
  static DWORD lastLog = 0;
  if (now - lastLog > 400) lastLog = now, LOG_I("weapons", "hand openness for the %s: %.0f%% closed", kJobNames[job], c * 100);
}
void SaveCurl(HandJob job) {
  if (job <= kJobNone || job >= kJobCount || g_liveCurl[job] < 0) return;
  char buf[32];
  snprintf(buf, sizeof buf, "%.3f", g_liveCurl[job].load());
  debugmenu::SetUserSetting(std::string("body.curl_") + kJobNames[job], buf);
  LOG_I("weapons", "hand openness saved for the %s: %s", kJobNames[job], buf);
  // The live value stays (it is the saved one) so the hand doesn't jump while the settings file is read again.
}
void CancelCurl(HandJob job) {
  if (job > kJobNone && job < kJobCount) g_liveCurl[job] = -1.f;
}
bool Adjusting() { return g_adjust.gun != kNone; }

bool DrawsGameWeapon() {
  return mod::Cfg()->GetBool("weapons.auto_draw", true) && mod::Cfg()->GetBool("weapons.game_models", true) && (g_held[0] != kNone || g_held[1] != kNone);
}

// 7o: hanging from a pipe (the game's hand-over-hand states, aiming from it included).
bool OnPipe(const std::string& s) { return s == "s_HandOverHand" || s == "s_HandOverHandFeetUp" || s == "s_HOHTargeting"; }
// 7o (user: "adding the aiming one handed on pipes to ladders, same rules"): ladders and vertical pipes. The game has no
// aiming state there, so the pistol is fired by the mod (LadderFire).
bool OnLadder(const std::string& s) { return s == "s_NarrowLadder" || s == "s_Pipe"; }

bool TakesReload() { return mod::Cfg()->GetBool("weapons.manual_reload", true) && (g_held[0] != kNone || g_held[1] != kNone); }

// 7h (user: "bullets spread waaaay to much ... When the laser is red ... have it so the guns are way more usable"; "The
// green laser doesn't guarantee a hit"): for the length of a shot (the game's fire functions, and the held gun's Timer,
// which repeats automatic fire) the gun's spread (EWeapon.Accuracy, RealAccuracy) is set to none and the aim target is
// put at the laser's spot plus the mod's own spread: none when the laser is green, otherwise a small cone,
// weapons.spread_deg_per_accuracy x the game's accuracy, at most weapons.spread_max_deg. Afterwards the game's values
// come back plus whatever the shot added (the kick), so the laser still turns red after a shot.
struct SpreadTake {
  int depth = 0;
  uintptr_t gun = 0;
  float acc = 0, real = 0;
  int32_t ammo = -1;
  std::string fn;
} g_spread;
uint32_t g_rand = 0x2545F491u;
double Rand01() {
  g_rand ^= g_rand << 13, g_rand ^= g_rand >> 17, g_rand ^= g_rand << 5;
  return (g_rand & 0xFFFFFF) / double(0x1000000);
}

uintptr_t HeldGunActor() {
  for (int k = 0; k < 2; ++k)
    if (g_held[k] != kNone) return g_games[g_held[k]].actor;
  return 0;
}

EventAction BeforeEvent(uintptr_t self, uintptr_t function) {
  if (!function || !self) return kRun;
  if (g_spread.depth > 0) return ++g_spread.depth, kTracked;  // Inside a shot: nested events are part of it.
  const bool ours = self == g_controller || self == g_games[kPistol].actor || self == g_games[kRifle].actor;
  if (!ours) return kRun;
  auto cfg = mod::Cfg();
  if (cfg->GetBool("weapons.manual_reload", true) && cfg->GetBool("weapons.enabled", true))
    for (uintptr_t f : g_ro.reloadFns)
      if (f && f == function) {
        static uintptr_t logged = 0;
        if (logged != function) logged = function, LOG_I("weapons", "the game's own reload (%s) skipped: reloads are the mod's", ue::ObjName(function).c_str());
        return kSkip;
      }
  const uintptr_t gun = HeldGunActor();
  if (!g_aimValid || !gun || g_trace.accuracy < 0 || g_trace.real < 0) return kRun;
  bool shot = false;
  for (uintptr_t f : g_ro.fireFns) shot = shot || (f && f == function);
  if (!shot && !(self == gun && ue::ObjName(function) == "Timer")) return kRun;
  float* acc = reinterpret_cast<float*>(gun + g_trace.accuracy);
  float* real = reinterpret_cast<float*>(gun + g_trace.real);
  g_spread = {1, gun, *acc, *real, Ammo(gun) ? Ammo(gun)[0] : -1, ue::ObjName(function)};
  *acc = 0, *real = 0;
  // The mod's spread: a random point in a cone round the barrel, through the laser's spot.
  double deg = 0;
  if (!g_laserGreen && !g_aimOnLight)  // 8f: on a shootable light: no spread.
    deg = std::min(std::max(g_spread.acc, 0.f) * cfg->GetFloat("weapons.spread_deg_per_accuracy", 1.0), cfg->GetFloat("weapons.spread_max_deg", 2.5));
  Vec3 target = g_aimPoint;
  if (deg > 0) {
    const Vec3 d = xrmath::Normalize(g_aimDir);
    const Vec3 side = xrmath::Normalize(std::fabs(d.z) < 0.9 ? xrmath::Cross(d, {0, 0, 1}) : xrmath::Cross(d, {1, 0, 0}));
    const Vec3 up = xrmath::Cross(side, d);
    const double reach = std::tan(deg * xrmath::kPi / 180.0) * std::sqrt(Rand01()), turn = Rand01() * 2 * xrmath::kPi;
    const Vec3 dir = Add(d, Add(Mul(side, reach * std::cos(turn)), Mul(up, reach * std::sin(turn))));
    // Moved sideways at the laser's spot by the cone's width there (from the gun).
    target = Add(g_aimPoint, Mul(xrmath::Sub(dir, d), xrmath::Length(xrmath::Sub(g_aimPoint, ReadVec(gun, g_off.location)))));
  }
  if (g_ro.target >= 0) WriteVec(g_controller, g_ro.target, target);
  static int logged = 0;
  if (logged++ < 5)
    LOG_I("weapons", "shot through %s: aimed at the laser's spot, spread %.2f deg (game's accuracy %.3f, laser %s)", g_spread.fn.c_str(), deg,
          g_spread.acc, g_laserGreen ? "green" : "red");
  return kTracked;
}

void AfterEvent() {
  if (g_spread.depth <= 0 || --g_spread.depth > 0) return;
  const uintptr_t gun = g_spread.gun;
  if (!ue::IsLive(gun)) return;
  float* acc = reinterpret_cast<float*>(gun + g_trace.accuracy);
  float* real = reinterpret_cast<float*>(gun + g_trace.real);
  *acc = g_spread.acc + std::max(*acc, 0.f), *real = g_spread.real + std::max(*real, 0.f);
  const int32_t* am = Ammo(gun);
  static int logged = 0;
  if (am && g_spread.ammo > am[0] && logged++ < 5) LOG_I("weapons", "a shot left in %s (accuracy back to %.3f)", g_spread.fn.c_str(), *acc);
  static const int lastHit = ue::OffsetOf("EWeapon", "LastHitLocation");
  static int landLogs = 0;
  if (am && g_spread.ammo > am[0] && lastHit >= 0) {
    // 9c (user's clip: the laser "getting stuck" on the cargo ship's deck stairs; the log: the laser stopped 1.3 m away on
    // SM_FrontDeckStairs-01_CAR_2, the shots landed 4-8 m beyond it): the stairs' collision is a block round their open
    // rails, which bullets pass through. A shot that lands well past the laser's spot on the thing the laser stopped on
    // marks that model as one the laser goes through (remembered, SCCTVR\laser_see_through.txt).
    const Vec3 h = ReadVec(gun, lastHit);
    const Vec3 dir = xrmath::Normalize(g_aimDir);
    const Vec3 off = xrmath::Sub(h, g_aimPoint);
    const double beyond = xrmath::Dot(off, dir);
    // 9d: and only a shot that kept to the laser's line (not one the spread threw wide, which lands beyond on a slope).
    const double side = xrmath::Length(xrmath::Sub(off, Mul(dir, beyond)));
    const double sideMax = std::max(15.0, double(mod::Cfg()->GetFloat("weapons.see_through_side_ratio", 0.05)) * beyond);
    if (beyond > 120 && side < sideMax && ue::IsLive(g_laserHit)) NoteSeeThrough(g_laserHit, beyond);
  }
  if (am && g_spread.ammo > am[0] && lastHit >= 0 && landLogs++ < 15) {  // 7z: the shot against the laser.
    const Vec3 h = ReadVec(gun, lastHit);
    LOG_I("weapons", "shot landed (%.0f, %.0f, %.0f), %.0f units from the laser's spot (%.0f, %.0f, %.0f) on %s", h.x, h.y, h.z,
          xrmath::Length(xrmath::Sub(h, g_aimPoint)), g_aimPoint.x, g_aimPoint.y, g_aimPoint.z, ue::IsLive(g_laserHit) ? ue::ObjName(g_laserHit).c_str() : "-");
  }
  // 7w: an SC-20K round fired one-handed kicks the gun in the hand (and the hand: a buzz).
  if (am && g_spread.ammo > am[0] && gun == g_games[kRifle].actor && g_support < 0 && mod::Cfg()->GetBool("weapons.rifle_recoil", true)) {
    for (int n = std::min(3, g_spread.ammo - am[0]); n > 0; --n) Kick();
    for (int k = 0; k < 2; ++k)
      if (g_held[k] == kRifle) xr::Pulse(k, 1.0f, 0.08f);
    static int kicks = 0;
    if (kicks++ < 3) LOG_I("weapons", "one-handed SC-20K shot: recoil kick %.2f", KickNow());
  }
}
Gun Held(int hand) { return static_cast<Gun>(g_held[hand].load()); }

bool g_hanging = false;  // On a ladder or pipe (the mod fires there itself).
bool GunInHand() { return g_held[0] != kNone || g_held[1] != kNone; }
// 9b: the other hand's gun is waiting for a magazine from the pouch (that grip is the magazine's, not the gadget pouch's).
bool WantsMagazine(int hand) {
  if (hand < 0 || hand > 1) return false;
  const Gun gn = static_cast<Gun>(g_held[1 - hand].load());
  if (gn == kNone) return false;
  const GameGun& gg = g_games[gn];
  const int32_t* am = Ammo(gg.actor);
  return am && (gg.mag == 1 || gg.mag == 2) && Spares(gg, am) > 0;
}
bool GadgetBelt(Vec3& at) {  // 9b: the gadget pouch now (tracking space, game thread).
  const xr::HeadPose& h = xr::Head();
  if (!g_haveGameYaw || !h.valid) return false;
  at = Add(h.position, xrmath::Rotate(YawQuat(g_gameYaw), GadgetOffset()));
  return true;
}
void LowerFor(unsigned ms) { g_lowerUntil = GetTickCount() + ms; }
bool GameGunOut(uintptr_t controller) {
  static const int activeGun = ue::OffsetOf("EPlayerController", "ActiveGun");
  return controller && activeGun >= 0 && ue::Read<uintptr_t>(controller + activeGun) != 0;
}
bool AltFireAllowed() {
  if (g_hanging) return false;
  if (g_held[0] == kPistol || g_held[1] == kPistol) return true;
  return (g_held[0] == kRifle || g_held[1] == kRifle) && g_support >= 0;  // 7w: the SC-20K's only in two hands.
}

struct HoldAim {
  DWORD until = 0, fired = 0;
  uintptr_t gun = 0;
  Vec3 hitWas{};
} g_holdAim;
// 7z: each tick for a quarter second after a hanging shot: the controller still faces the laser's spot (from Sam's eye),
// and the shot's landing (EWeapon.LastHitLocation) is logged when it changes, with how long after the call.
void HoldHangingAim() {
  if (!g_holdAim.until || !g_controller) return;
  static const int eyeH = ue::OffsetOf("Pawn", "BaseEyeHeight"), lastHit = ue::OffsetOf("EWeapon", "LastHitLocation");
  const DWORD now = GetTickCount();
  if (now > g_holdAim.until || !ue::IsLive(g_holdAim.gun)) {
    g_holdAim.until = 0;
    return;
  }
  const uintptr_t pawn = g_off.pawn >= 0 ? ue::Read<uintptr_t>(g_controller + g_off.pawn) : 0;
  if (pawn && g_off.location >= 0 && g_off.rotation >= 0) {
    const Vec3 eye = Add(ReadVec(pawn, g_off.location), {0, 0, eyeH >= 0 ? ue::Read<float>(pawn + eyeH) : 64.0});
    const Vec3 d = xrmath::Sub(g_aimPoint, eye);
    const int32_t r[3] = {xrmath::ToUnits(std::atan2(d.z, std::hypot(d.x, d.y))), xrmath::ToUnits(std::atan2(d.y, d.x)), 0};
    WriteRot(g_controller, r);
  }
  if (g_controller && g_ro.target >= 0) WriteVec(g_controller, g_ro.target, g_aimPoint);
  if (lastHit >= 0) {
    const Vec3 h = ReadVec(g_holdAim.gun, lastHit);
    if (xrmath::Length(xrmath::Sub(h, g_holdAim.hitWas)) > 0.5) {
      static int logs = 0;
      if (logs++ < 12)
        LOG_I("weapons", "hanging shot landed %lu ms after the call at (%.0f, %.0f, %.0f), laser spot (%.0f, %.0f, %.0f)", now - g_holdAim.fired, h.x, h.y, h.z,
              g_aimPoint.x, g_aimPoint.y, g_aimPoint.z);
      g_holdAim.hitWas = h;
    }
  }
}

// 7r: a shot the mod fires itself (ladders, pipes): outside its aiming state the game shoots along the controller's
// view, so for the shot the view is turned onto the laser's spot (from Sam's eye) and put back.
void ShootAtLaser(GameGun& g, uintptr_t fn) {
  static const int eyeH = ue::OffsetOf("Pawn", "BaseEyeHeight");
  if (g_controller && g_ro.target >= 0) WriteVec(g_controller, g_ro.target, g_aimPoint);
  int32_t saved[3] = {0, 0, 0};
  const bool turn = g_controller && g.pawn && g_off.rotation >= 0 && g_off.location >= 0;
  if (turn) {
    ReadRot(g_controller, saved);
    const Vec3 eye = Add(ReadVec(g.pawn, g_off.location), {0, 0, eyeH >= 0 ? ue::Read<float>(g.pawn + eyeH) : 64.0});
    const Vec3 d = xrmath::Sub(g_aimPoint, eye);
    const int32_t aimRot[3] = {xrmath::ToUnits(std::atan2(d.z, std::hypot(d.x, d.y))), xrmath::ToUnits(std::atan2(d.y, d.x)), 0};
    WriteRot(g_controller, aimRot);
  }
  // 7z: the game may trace the shot later (the gun's own update), after the view is put back: the aim is held on the
  // laser's spot for a quarter second (HoldHangingAim, each tick), and where the shot lands is logged when it changes.
  g_holdAim.until = GetTickCount() + 250, g_holdAim.gun = g.actor, g_holdAim.fired = GetTickCount();
  static const int lastHitOff = ue::OffsetOf("EWeapon", "LastHitLocation");
  if (lastHitOff >= 0) g_holdAim.hitWas = ReadVec(g.actor, lastHitOff);
  // 7y (user: "when hanging from a pole my bullets still didn't go everywhere I pointed them"): the log showed shots
  // landing on the floor below Sam, at the angle the game's third-person camera looks down at him - outside its aiming
  // state the game shoots from its camera (EPlayerController.m_camera) along its view. So for the shot that camera is
  // put on the muzzle, looking at the laser's spot, and put back.
  static const int camOff = ue::OffsetOf("EPlayerController", "m_camera");
  const uintptr_t cam = g_controller && camOff >= 0 ? ue::Read<uintptr_t>(g_controller + camOff) : 0;
  const bool moveCam = cam && ue::IsLive(cam) && g_off.location >= 0 && g_off.rotation >= 0;
  int32_t camRot[3] = {0, 0, 0};
  Vec3 camLoc{};
  if (moveCam) {
    camLoc = ReadVec(cam, g_off.location), ReadRot(cam, camRot);
    const Vec3 d = xrmath::Sub(g_aimPoint, g_muzzleWorld);
    const int32_t r[3] = {xrmath::ToUnits(std::atan2(d.z, std::hypot(d.x, d.y))), xrmath::ToUnits(std::atan2(d.y, d.x)), 0};
    WriteVec(cam, g_off.location, g_muzzleWorld), WriteRot(cam, r);
  }
  camera::CallFunction(g.actor, fn, nullptr);
  if (moveCam) WriteVec(cam, g_off.location, camLoc), WriteRot(cam, camRot);
  if (turn) WriteRot(g_controller, saved);
  static int logs = 0;
  if (logs++ < 3) LOG_I("weapons", "hanging shot: the game's camera %s for it", moveCam ? "moved onto the muzzle" : "NOT found");
}

void OnPlayerTick(uintptr_t controller, const bool grips[2], bool reloadPressed, bool adjustHeld, bool adjustTap, bool altTap) {
  auto cfg = mod::Cfg();
  if (!cfg->GetBool("weapons.enabled", true)) {
    g_held[0] = g_held[1] = kNone, g_support = -1;
    xr::SetHandSwing(0, false), xr::SetHandSwing(1, false);
    return;
  }
  const xr::HeadPose& head = xr::Head();
  if (!head.valid) return;
  static BodyYaw body;
  const double yaw = body.Update(head.orientation);
  g_gameYaw = yaw, g_haveGameYaw = true;  // 9b: for the gadget pouch.
  const std::string& liveState = comfort::LiveState(controller);
  const bool onPipe = OnPipe(liveState) || OnLadder(liveState);  // 7o: hanging one-handed: the pistol only.
  // 8l (user: "when holding a guard you can grab your gun with the right hand and fire it"): holding a guard (the game's
  // s_Grab, s_GrabTargeting with a gun up) the right hand draws the pistol - the guard's body in reach doesn't stop it.
  const bool holdingGuard = liveState == "s_Grab" || liveState == "s_GrabTargeting";
  for (int k = 0; k < 2; ++k) {
    const bool pressed = grips[k] && !g_gripWas[k], released = !grips[k] && g_gripWas[k];
    g_gripWas[k] = grips[k];
    const xr::HeadPose& hand = xr::Hand(k).grip;
    if (released) {
      for (Gun gn : {kPistol, kRifle})  // 6x: a magazine let go of goes back to the pouch.
        if (g_games[gn].magHand == k) g_games[gn].magHand = -1, g_games[gn].mag = 2, SetActorHidden(MagActor(g_games[gn]), true);
      if (g_held[k] != kNone) LOG_I("weapons", "%s hand put the %s back", k == 0 ? "left" : "right", g_held[k] == kPistol ? "pistol" : "SC-20K");
      if (g_held[k] == kRifle && g_support >= 0) g_support = -1;
      g_held[k] = kNone;
      if (g_support == k) g_support = -1;
      continue;
    }
    if (!pressed || !hand.valid || Holding(k)) continue;
    // 6x: the pouch on the hip (the side away from the guns): a fresh magazine for a gun in the other hand whose
    // magazine is out, while it has spares.
    {
      const int o = 1 - k;
      const Gun gn = static_cast<Gun>(g_held[o].load());
      GameGun& gg = g_games[gn];
      int32_t* am = gn != kNone ? Ammo(gg.actor) : nullptr;
      const Vec3 pouch = PouchPos(head.position, yaw);
      if (gn != kNone && am && (gg.mag == 1 || gg.mag == 2) && Spares(gg, am) > 0 &&
          xrmath::Length(xrmath::Sub(hand.position, pouch)) < cfg->GetFloat("weapons.pouch_reach_m", 0.2)) {
        gg.mag = 3, gg.magHand = k;
        SetActorHidden(MagActor(gg), false);
        xr::Pulse(k, 0.5f, 0.05f);
        LOG_I("weapons", "%s hand took a magazine from the pouch", k == 0 ? "left" : "right");
        continue;
      }
    }
    // The other hand has the SC-20K: this one takes its front module.
    const int other = 1 - k;
    if (g_held[other] == kRifle && g_support < 0) {
      Quat q;
      Vec3 t;
      HeldPose(FromXr(xr::Hand(other).grip), FromXr(xr::Hand(other).aim), nullptr, q, t, kRifle, other);
      // 8c (user: "if the player grips around that area it'll just snap to where the grip is so it's more seamless"):
      // a grip anywhere along the gun's front half - within weapons.support_reach_m of the barrel line from
      // weapons.support_from_cm ahead of the trigger hand to the muzzle end - takes the front grip (and the hand snaps
      // onto it), as well as one near the front grip itself.
      const Vec3 fwd = xrmath::Rotate(q, {0, 0, -1});
      const Vec3 rel = xrmath::Sub(hand.position, t);
      const double along = std::clamp(xrmath::Dot(rel, fwd), cfg->GetFloat("weapons.support_from_cm", 12) / 100, cfg->GetFloat("weapons.support_to_cm", 65) / 100);
      const double offLine = xrmath::Length(xrmath::Sub(rel, Mul(fwd, along)));
      if (offLine < cfg->GetFloat("weapons.support_reach_m", 0.15) ||
          xrmath::Length(xrmath::Sub(hand.position, ForegripWorld(q, t))) < cfg->GetFloat("weapons.support_reach_m", 0.15)) {
        g_support = k;
        xr::Pulse(k, 0.4f, 0.05f);
        LOG_I("weapons", "%s hand holds the SC-20K's front", k == 0 ? "left" : "right");
        continue;
      }
    }
    // A holster within reach (the nearest), its gun not in the other hand - unless a body is in reach (7c).
    if (!(holdingGuard && k == input::kRight) && bodies::BodyInReach(controller, k)) continue;
    if (holdingGuard && k != input::kRight) continue;  // (The left hand holds him.)
    Gun best = kNone;
    std::string misses;  // How far each holster was (tuning, logged on a miss).
    double bestD = 1e9;
    for (Gun gun : {kPistol, kRifle}) {
      if (g_held[other] == gun) continue;
      // 7o (user: "detect if the player is one hand holding a pipe and let them pull out the pistol and fire it but not
      // the rifle"): hanging from a pipe, only the pistol comes out, and only with the other hand still on the pipe.
      if (onPipe && (gun == kRifle || !grips[other])) continue;
      if (holdingGuard && gun == kRifle) continue;  // 8l: one hand free - the pistol only, as the game allows.
      const double reach = cfg->GetFloat(gun == kPistol ? "weapons.pistol_reach_m" : "weapons.rifle_reach_m", gun == kPistol ? 0.12 : 0.20);  // 8k: pistol 12 cm (was 22 - grabbed by accident).
      const double d = xrmath::Length(xrmath::Sub(hand.position, HolsterPos(gun, head.position, yaw)));
      if (gun == kRifle) {  // Only from behind the shoulder (the chest is the knife's).
        const Vec3 rel = xrmath::Rotate(xrmath::Conjugate(YawQuat(yaw)), xrmath::Sub(hand.position, head.position));
        if (rel.z < cfg->GetFloat("weapons.rifle_behind_m", 0.08)) continue;
      }
      misses += (misses.empty() ? "" : ", ") + std::string(gun == kPistol ? "pistol " : "SC-20K ") + std::to_string(int(d * 100)) + " cm";
      if (d < reach && d < bestD) bestD = d, best = gun;
    }
    if (best == kNone && !misses.empty()) LOG_D("weapons", "%s grip, no holster in reach (%s)", k == 0 ? "left" : "right", misses.c_str());
    if (best != kNone) {
      g_held[k] = best;
      xr::Pulse(k, 0.6f, 0.06f);
      LOG_I("weapons", "%s hand drew the %s (%.0f cm from its holster)", k == 0 ? "left" : "right", best == kPistol ? "pistol" : "SC-20K",
            bestD * 100);
    }
  }
  UpdateTwoHandSwing();  // 9b.
  if (reloadPressed && TakesReload()) {  // 6x: the reload button drops the magazine of the gun in hand.
    ResolveReload();
    for (int k = 0; k < 2; ++k)
      if (g_held[k] != kNone) {
        Eject(g_games[g_held[k]], static_cast<Gun>(g_held[k].load()));
        break;
      }
  }
  // 7n: the grip adjustment. A long press (off hand's X) with a gun in hand freezes that gun where it is; the hand
  // moves to where it should hold it (and, for the SC-20K, the other hand onto its front); a short press saves that
  // placement for the gun (and the front grip's), letting go of the gun cancels.
  // 7v: the same for a magazine in hand (its place and turn in the hand, per gun), and while either is frozen the
  // adjusting hands' thumbsticks open (up) or close (down) them for that job, saved with the placement.
  const HandJob gunJob = g_adjust.gun == kRifle ? kJobRifle : kJobPistol;
  if (g_adjust.gun != kNone && g_adjust.mag) {
    const int k = g_adjust.hand;
    GameGun& g = g_games[g_adjust.gun];
    const xr::HeadPose& hg = xr::Hand(k).grip;
    const xr::HeadPose& ha = xr::Hand(k).aim;
    if (g.mag != 3 || g.magHand != k) {
      LOG_I("weapons", "magazine adjustment cancelled (the magazine left the hand)");
      CancelCurl(kJobMag);
      g_adjust = {};
    } else if (adjustTap && hg.valid && ha.valid) {
      // The frozen magazine relative to the hand: its aim frame at the grip.
      const Quat hq = ha.orientation;
      const Quat kq = xrmath::Mul(xrmath::Conjugate(hq), g_adjust.q);
      const Vec3 kt = xrmath::Rotate(xrmath::Conjugate(hq), xrmath::Sub(g_adjust.t, hg.position));
      const std::string key = std::string("weapons.mag_adjust_") + GunKey(g_adjust.gun) + "_";
      auto put = [&](const char* name, double v) {
        char buf[32];
        snprintf(buf, sizeof buf, "%.4f", v);
        debugmenu::SetUserSetting(key + name, buf);
      };
      put("x", kt.x * 100), put("y", kt.y * 100), put("z", kt.z * 100), put("qx", kq.x), put("qy", kq.y), put("qz", kq.z), put("qw", kq.w);
      SaveCurl(kJobMag);
      xr::Pulse(k, 0.8f, 0.12f);
      LOG_I("weapons", "magazine placement saved for the %s: shift (%.1f, %.1f, %.1f) cm", g_adjust.gun == kRifle ? "SC-20K" : "pistol", kt.x * 100,
            kt.y * 100, kt.z * 100);
      g_adjust = {};
    } else {
      CurlStick(k, kJobMag);
    }
  } else if (g_adjust.gun != kNone) {
    const int k = g_adjust.hand;
    const Pose grip = FromXr(xr::Hand(k).grip), aim = FromXr(xr::Hand(k).aim);
    if (g_held[k] != g_adjust.gun) {
      LOG_I("weapons", "grip adjustment cancelled (the gun was let go)");
      CancelCurl(gunJob), CancelCurl(kJobFront);
      g_adjust = {};
    } else if (!adjustTap) {
      CurlStick(k, gunJob);
      if (g_adjust.gun == kRifle && grips[1 - k]) CurlStick(1 - k, kJobFront);
    } else if (adjustTap && grip.valid && aim.valid) {
      SaveCurl(gunJob);
      if (g_adjust.gun == kRifle) SaveCurl(kJobFront);
      Quat dq;
      Vec3 dt;
      DefaultHeldPose(grip, aim, nullptr, dq, dt);
      const Quat kq = xrmath::Mul(xrmath::Conjugate(dq), g_adjust.q);
      const Vec3 kt = xrmath::Rotate(xrmath::Conjugate(dq), xrmath::Sub(g_adjust.t, dt));
      const std::string key = std::string("weapons.adjust_") + GunKey(g_adjust.gun) + (k ? "_r_" : "_l_");
      auto put = [&](const char* name, double v) {
        char buf[32];
        snprintf(buf, sizeof buf, "%.4f", v);
        debugmenu::SetUserSetting(key + name, buf);
      };
      put("x", kt.x * 100), put("y", kt.y * 100), put("z", kt.z * 100), put("qx", kq.x), put("qy", kq.y), put("qz", kq.z), put("qw", kq.w), put("saved", 1);
      std::string front;
      const xr::HeadPose& other = xr::Hand(1 - k).grip;
      if (g_adjust.gun == kRifle && grips[1 - k] && other.valid) {  // 8g: the support hand as it holds the frozen gun now.
        const Quat gi = xrmath::Conjugate(g_adjust.q);
        g_supportSaved = {true, xrmath::Mul(gi, other.orientation), xrmath::Rotate(gi, xrmath::Sub(other.position, g_adjust.t))};
        auto putS = [](const char* name, double v) {
          char buf[32];
          snprintf(buf, sizeof buf, "%.4f", v);
          debugmenu::SetUserSetting(std::string("weapons.support_") + name, buf);
        };
        putS("x", g_supportSaved.t.x * 100), putS("y", g_supportSaved.t.y * 100), putS("z", g_supportSaved.t.z * 100);
        putS("qx", g_supportSaved.q.x), putS("qy", g_supportSaved.q.y), putS("qz", g_supportSaved.q.z), putS("qw", g_supportSaved.q.w), putS("saved", 1);
        front = ", support hand saved too";
      }
      xr::Pulse(k, 0.8f, 0.12f);
      LOG_I("weapons", "grip adjustment saved for the %s: shift (%.1f, %.1f, %.1f) cm%s", g_adjust.gun == kRifle ? "SC-20K" : "pistol", kt.x * 100,
            kt.y * 100, kt.z * 100, front.c_str());
      g_adjust = {};
    }
  } else if (adjustHeld) {
    for (int gn : {kPistol, kRifle}) {  // A magazine in hand first: holding one while pressing X means it.
      GameGun& g = g_games[gn];
      if (g_adjust.gun != kNone || g.mag != 3 || g.magHand < 0) continue;
      const int k = g.magHand;
      if (!xr::Hand(k).grip.valid || !xr::Hand(k).aim.valid) continue;
      g_adjust.gun = gn, g_adjust.hand = k, g_adjust.mag = true;
      MagPose(gn, k, g_adjust.q, g_adjust.t);
      xr::Pulse(k, 0.5f, 0.3f);
      LOG_I("weapons", "magazine adjustment: the magazine is held still - move your hand to hold it, push the stick up/down to open/close the "
                       "hand, then tap X to save");
    }
    for (int k : {1, 0})
      // 8n (user: "when holding a gun I can hold down X to adjust the offset"): X held with a gun moves the hand and gun
      // together now (body::HandAdjustTick); the gun in the hand is placed in the hand editor (or this, with weapons.x_adjusts_grip).
      if (g_held[k] != kNone && g_adjust.gun == kNone && mod::Cfg()->GetBool("weapons.x_adjusts_grip", false)) {
        const Pose grip = FromXr(xr::Hand(k).grip), aim = FromXr(xr::Hand(k).aim);
        if (!grip.valid || !aim.valid) continue;
        g_adjust.gun = g_held[k], g_adjust.hand = k;
        HeldPose(grip, aim, nullptr, g_adjust.q, g_adjust.t, g_adjust.gun, k);
        xr::Pulse(k, 0.5f, 0.3f);
        LOG_I("weapons", "grip adjustment: the %s is held still - move your hand to hold it, then tap X to save",
              g_adjust.gun == kRifle ? "SC-20K" : "pistol");
      }
  }
  // 7o: on a ladder (7p: and a pipe, so the free hand keeps moving him) there's no aiming, so the pistol in hand is fired by the mod: the gun hand's trigger pulled
  // past 0.8 calls the gun's own EWeapon.FireWeapon (the shot, its sound and ammo are the game's; the aim target is the
  // laser's spot, set every tick). Logged the first times with what it did to the magazine.
  {
    HoldHangingAim();  // 7z.
    static bool trigWas[2] = {false, false};
    static DWORD lastShot = 0;
    input::HandControls hc[2];
    xr::Controls(hc);
    for (int k = 0; k < 2; ++k) {
      const bool pulled = trigWas[k] ? hc[k].trigger > 0.5f : hc[k].trigger > 0.8f;
      const bool hanging = OnLadder(liveState) || liveState == "s_HandOverHand" || liveState == "s_HandOverHandFeetUp";  // 7p: pipes too.
      if (pulled && !trigWas[k] && hanging && g_held[k] == kPistol && GetTickCount() - lastShot > 120 && !wrist::MenuOpen()) {
        lastShot = GetTickCount();
        ResolveReload();
        GameGun& g = g_games[kPistol];
        int32_t* am = Ammo(g.actor);
        const uintptr_t fire = g_ro.fireFns[3];
        const int before = am ? am[0] : -1;
        if (am && am[0] <= 0) {
          // 7z (user: "when ammo is out the out of ammo click doesn't play"): the gun's own EmptySound (the name wasn't loaded).
          static const int emptyOff = ue::OffsetOf("EWeapon", "EmptySound");
          const uintptr_t es = emptyOff >= 0 ? ue::Read<uintptr_t>(g.actor + emptyOff) : 0;
          if (es) PlaySndObj(g.actor, es);
          else PlaySnd(g.actor, "Play_Sfx_FN57_Empty");
        } else if (fire && ue::IsLive(g.actor) && ue::Read<uint8_t>(fire + 0x73) == 0) {
          if (g_controller && g_ro.target >= 0) WriteVec(g_controller, g_ro.target, g_aimPoint);
          // 7r (user: "hanging from the pole with the gun the bullets wouldn't go where I aimed"): outside its aiming state
          // the game shoots along the controller's view, so for the shot the view is turned onto the laser's spot (from
          // Sam's eye) and put back. Where the shot hit (EWeapon.LastHitLocation) is logged against the spot.
          static const int lastHit = ue::OffsetOf("EWeapon", "LastHitLocation");
          ShootAtLaser(g, fire);
          // 7z (user: "When firing from hanging from a pipe the gun sound isn't playing"): FireWeapon alone doesn't sound
          // it (the game's firing state does), so the gun's own single-shot sound is played when a round left.
          static const int shotSnd = ue::OffsetOf("EWeapon", "FireSingleShotSound");
          if (am && am[0] < before && shotSnd >= 0) {
            const uintptr_t s = ue::Read<uintptr_t>(g.actor + shotSnd);
            PlaySndObj(g.actor, s);
            static int sndLogs = 0;
            if (sndLogs++ < 3) LOG_I("weapons", "hanging shot sound: %s", s ? ue::ObjName(s).c_str() : "NONE on the gun");
          }
          static int hitLogs = 0;
          if (lastHit >= 0 && hitLogs++ < 8) {
            const Vec3 h = ReadVec(g.actor, lastHit);
            LOG_I("weapons", "ladder/pipe shot hit (%.0f, %.0f, %.0f), aimed at (%.0f, %.0f, %.0f)", h.x, h.y, h.z, g_aimPoint.x, g_aimPoint.y, g_aimPoint.z);
          }
        }
        static int logged = 0;
        if (logged++ < 5)
          LOG_I("weapons", "ladder shot: FireWeapon %s (%u parameters), magazine %d -> %d", fire ? "called" : "MISSING", fire ? ue::Read<uint8_t>(fire + 0x73) : 0u,
                before, am ? am[0] : -1);
      }
      trigWas[k] = pulled;
    }
    // 7w: A on a ladder or pipe: the pistol's alternate fire, the same way (EWeapon.AltFireWeapon).
    const bool hanging = OnLadder(liveState) || liveState == "s_HandOverHand" || liveState == "s_HandOverHandFeetUp";
    g_hanging = hanging;
    const uintptr_t alt = g_ro.fireFns[7];
    if (altTap && hanging && (g_held[0] == kPistol || g_held[1] == kPistol)) {
      GameGun& g = g_games[kPistol];
      const bool ok = alt && ue::IsLive(g.actor) && ue::Read<uint8_t>(alt + 0x73) == 0;
      if (ok) ShootAtLaser(g, alt);
      LOG_I("weapons", "ladder/pipe alternate fire: AltFireWeapon %s", ok ? "called" : alt ? "has parameters - not called" : "MISSING");
    }
  }
  UpdateGameGuns(controller, yaw);
  ArmGame(controller);
}

void Compose(gloves::Hand hands[2], const Pose aim[2], const Pose& head, std::vector<mesh::Vertex>& out) {
  auto cfg = mod::Cfg();
  if (!cfg->GetBool("weapons.enabled", true) || !head.valid) return;
  static BodyYaw body;
  const double yaw = body.Update(head.orientation);
  const double scale = cfg->GetFloat("weapons.model_scale", 1.0);
  const int support = g_support;
  const bool gameModels = cfg->GetBool("weapons.game_models", true);  // The game's own guns are in use: no mod models.
  auto build = [&](Gun gun, const Quat& q, const Vec3& t) {
    if (gameModels) return;
    mesh::Builder b;
    if (gun == kPistol) guns::BuildPistol(b), guns::BuildPistolMag(b);
    else guns::BuildRifle(b), guns::BuildRifleMag(b);
    mesh::Place(b.v, 0, q, t, scale);
    out.insert(out.end(), b.v.begin(), b.v.end());
  };
  bool drawn[3] = {false, false, false};
  for (int k = 0; k < 2; ++k) {
    const Gun gun = static_cast<Gun>(g_held[k].load());
    if (gun == kNone || !hands[k].valid || !aim[k].valid) continue;
    const Pose grip{true, hands[k].orientation, hands[k].position};
    const int s = gun == kRifle && support == 1 - k && hands[1 - k].valid ? 1 - k : -1;
    const Pose sup{s >= 0, s >= 0 ? hands[s].orientation : Quat{0, 0, 0, 1}, s >= 0 ? hands[s].position : Vec3{0, 0, 0}};
    Quat q;
    Vec3 t;
    HeldPose(grip, aim[k], s >= 0 ? &sup : nullptr, q, t, gun, k);
    build(gun, q, t);
    drawn[gun] = true;
    // Holding poses: the fist round the grip, the index along the frame and onto the trigger as it's pulled.
    hands[k].curl = 0.80f, hands[k].thumb = 0.70f, hands[k].index = 0.12f + 0.50f * hands[k].trigger;
    // 7e: the fingers hug the grip (its radius); the hand sits with the grip on the controller's handle axis.
    if (cfg->GetBool("body.glove_grip", true))
      hands[k].wrapRadius = static_cast<float>(cfg->GetFloat(gun == kPistol ? "weapons.pistol_grip_radius_cm" : "weapons.rifle_grip_radius_cm",
                                                             gun == kPistol ? 1.5 : 1.7) / 100),
      hands[k].thumb = 0.95f;
    if (s >= 0) {  // The support hand closes round the front module and sits on it.
      hands[s].curl = 0.88f, hands[s].index = 0.88f, hands[s].thumb = 0.85f;
      hands[s].position = ForegripWorld(q, t);
      if (cfg->GetBool("body.glove_grip", true))
        hands[s].wrapRadius = static_cast<float>(cfg->GetFloat("weapons.foregrip_radius_cm", 2.0) / 100), hands[s].index = 1.0f, hands[s].thumb = 0.95f;
    }
  }
  // 7v: each hand's openness for its job (set while adjusting, body.curl_<job>). Round a handle the fingers open off
  // it from the default hold (0.8) down; the gun hand's index stays on the trigger.
  for (int k = 0; k < 2; ++k) {
    const float c = JobCurl(k);
    if (c < 0 || !hands[k].valid) continue;
    const HandJob job = JobOf(k);
    const bool wrap = hands[k].wrapRadius > 0;
    hands[k].curl = c;
    hands[k].thumb = wrap ? std::min(0.95f, c / 0.8f * 0.95f) : c * 0.875f;
    if (job != kJobPistol && job != kJobRifle) hands[k].index = c;
  }
  // 8h: fingers set by the hand tool. The gloves bend the middle, ring and little fingers together (the middle's value).
  for (int k = 0; k < 2; ++k) {
    if (!hands[k].valid) continue;
    const float thumb = JobFinger(k, 0), index = JobFinger(k, 1), middle = JobFinger(k, 2);
    const HandJob job = JobOf(k);
    if (thumb >= 0) hands[k].thumb = thumb;
    if (index >= 0) hands[k].index = job == kJobPistol || job == kJobRifle ? std::max(index, hands[k].trigger) : index;
    if (middle >= 0) hands[k].curl = middle;
  }
  if (cfg->GetBool("weapons.show_pouch", true) && cfg->GetBool("weapons.manual_reload", true)) {
    mesh::Builder b;
    BuildPouch(b);
    mesh::Place(b.v, 0, YawQuat(yaw), PouchPos(head.position, yaw), 1.0);
    out.insert(out.end(), b.v.begin(), b.v.end());
  }
  if (cfg->GetBool("input.gadget_belt", true) && cfg->GetEnum("input.gadget_spot", "chest") == "belt" && throwing::GadgetKinds() > 0) {  // 9b: the belt pouch (only with gadgets on him; the chest spot shows nothing but the item taken).
    mesh::Builder b;
    BuildPouch(b);
    mesh::Place(b.v, 0, YawQuat(yaw), Add(head.position, xrmath::Rotate(YawQuat(yaw), GadgetOffset())), 1.0);
    out.insert(out.end(), b.v.begin(), b.v.end());
  }
  if (gameModels || !cfg->GetBool("weapons.show_holstered", true)) return;
  for (Gun gun : {kPistol, kRifle}) {
    if (drawn[gun]) continue;
    Quat q;
    Vec3 t;
    HolsteredPose(gun, head.position, yaw, q, t);
    build(gun, q, t);
  }
}

}  // namespace scctvr::weapons

namespace scctvr::weapons {

bool Laser(const Pose grip[2], const Pose aim[2], xrmath::Vec3& from, xrmath::Vec3& to, bool& green) {
  if (!mod::Cfg()->GetBool("weapons.laser", true) || !mod::Cfg()->GetBool("weapons.game_models", true)) return false;
  for (int k = 0; k < 2; ++k) {
    const int gun = g_held[k];
    if (gun == kNone || gun != g_laserGun || !grip[k].valid || !aim[k].valid) continue;
    const int s = gun == kRifle && g_support == 1 - k && grip[1 - k].valid ? 1 - k : -1;
    Quat q;
    Vec3 t;
    HeldPose(grip[k], aim[k], s >= 0 ? &grip[s] : nullptr, q, t, gun, k);
    from = Add(t, xrmath::Rotate(q, {g_laserLocal[0], g_laserLocal[1], g_laserLocal[2]}));
    to = Add(from, Mul(xrmath::Rotate(q, {0, 0, -1}), g_laserLen));
    green = g_laserGreen;
    return true;
  }
  return false;
}

// 7c (user: "put the ammo count as floating text next to the gun while being held"): on the gun's inner side (towards
// the body), a little above and forward of the grip.
bool AmmoLabel(const Pose grip[2], const Pose aim[2], xrmath::Vec3& at, std::string& text) {
  auto cfg = mod::Cfg();
  if (!cfg->GetBool("weapons.ammo_counter", true) || !cfg->GetBool("weapons.game_models", true)) return false;
  for (int k = 0; k < 2; ++k) {
    const int gun = g_held[k];
    if (gun == kNone || !grip[k].valid || !aim[k].valid) continue;
    const int clip = g_ammoShown[gun][0], spare = g_ammoShown[gun][1];
    if (clip < 0) return false;  // 7d: "when a gun runs out of ammo the ammo counter disappears" (spares went below 0).
    const int s = gun == kRifle && g_support == 1 - k && grip[1 - k].valid ? 1 - k : -1;
    Quat q;
    Vec3 t;
    HeldPose(grip[k], aim[k], s >= 0 ? &grip[s] : nullptr, q, t, gun, k);
    const double inner = k == 1 ? -1.0 : 1.0;  // Right hand: the gun's left.
    at = Add(t, xrmath::Rotate(q, {inner * cfg->GetFloat("weapons.ammo_counter_side_m", 0.07), 0.05, -0.04}));
    char buf[32];
    snprintf(buf, sizeof buf, "%d / %d", clip, spare);
    text = buf;
    return true;
  }
  return false;
}

}  // namespace scctvr::weapons

namespace scctvr::weapons {
bool CaptureFrame(int hand, Quat& baseQ, Vec3& baseT, Quat& adjQ, Vec3& adjT, std::string& keys, std::string& name,
                  std::vector<uintptr_t>& actors) {
  if (hand < 0 || hand > 1) return false;
  const int gun = g_held[hand];
  if (gun != kPistol && gun != kRifle) return false;
  const GameGun& g = g_games[gun];
  if (!g.actor || !ue::IsLive(g.actor)) return false;
  const Pose grip = FromXr(xr::Hand(hand).grip), aim = FromXr(xr::Hand(hand).aim);
  if (!grip.valid || !aim.valid) return false;
  DefaultHeldPose(grip, aim, nullptr, baseQ, baseT);
  Adjustment(gun, hand, adjQ, adjT);
  keys = std::string("weapons.adjust_") + GunKey(gun) + (hand ? "_r_" : "_l_");  // 8p: the editor saves this hand's own
  name = gun == kRifle ? "SC-20K" : "Pistol";
  actors = {g.actor};
  for (const Child& c : g.kids)
    if (c.actor && ue::IsLive(c.actor)) actors.push_back(c.actor);
  return true;
}
}  // namespace scctvr::weapons

namespace scctvr::weapons {
// 8l (user: "for the rifle I can adjust the position of the off hand as well"): for the hand editor's capture, the hand on
// the SC-20K's front - which hand, the gun's frame as SupportGripPose holds it against the item frame the editor shows
// (DefaultHeldPose then Adjustment; the two-handed hold can turn the gun from it), and the hand in the gun's frame (what
// weapons.support_* save).
bool SupportFrame(int& hand, Quat& gunQ, Vec3& gunT, Quat& relQ, Vec3& relT) {
  hand = g_support;
  if (hand < 0 || hand > 1 || g_held[1 - hand] != kRifle) return false;
  Quat sq;
  Vec3 st;
  if (!SupportGripPose(hand, sq, st)) return false;
  const int h = 1 - hand;
  const Pose grip = FromXr(xr::Hand(h).grip), aim = FromXr(xr::Hand(h).aim), sup = FromXr(xr::Hand(hand).grip);
  if (!grip.valid || !aim.valid || !sup.valid) return false;
  Quat gq, bq, aq;
  Vec3 gt, bt, at;
  HeldPose(grip, aim, &sup, gq, gt, kRifle, h);
  DefaultHeldPose(grip, aim, nullptr, bq, bt);
  Adjustment(kRifle, h, aq, at);
  const Quat iq = xrmath::Mul(bq, aq);
  const Vec3 it = Add(bt, xrmath::Rotate(bq, at));
  gunQ = xrmath::Mul(xrmath::Conjugate(iq), gq), gunT = xrmath::Rotate(xrmath::Conjugate(iq), xrmath::Sub(gt, it));
  relQ = xrmath::Mul(xrmath::Conjugate(gq), sq), relT = xrmath::Rotate(xrmath::Conjugate(gq), xrmath::Sub(st, gt));
  return true;
}
}  // namespace scctvr::weapons

namespace scctvr::weapons {
// 8n (user: "check if the model grabber works on the ammo clips" - it didn't: only guns and throwables were taken): the
// magazine in a hand, for the hand editor - its frame before the saved placement (the hand's aim frame at its grip, as
// MagPose has it), that placement (weapons.mag_adjust_<gun>_*) and its actor.
bool CaptureMagFrame(int hand, Quat& baseQ, Vec3& baseT, Quat& adjQ, Vec3& adjT, std::string& keys, std::string& name,
                     std::vector<uintptr_t>& actors) {
  for (int gun : {kPistol, kRifle}) {
    const GameGun& g = g_games[gun];
    if (g.mag != 3 || g.magHand != hand) continue;
    const uintptr_t m = MagActor(g);
    const xr::HeadPose& grip = xr::Hand(hand).grip;
    const xr::HeadPose& aim = xr::Hand(hand).aim;
    if (!m || !ue::IsLive(m) || !grip.valid || !aim.valid) return false;
    baseQ = aim.orientation, baseT = grip.position;
    MagAdjustment(gun, adjQ, adjT);
    keys = std::string("weapons.mag_adjust_") + GunKey(gun) + "_";
    name = gun == kRifle ? "SC-20K magazine" : "Pistol magazine";
    actors = {m};
    return true;
  }
  return false;
}
}  // namespace scctvr::weapons
