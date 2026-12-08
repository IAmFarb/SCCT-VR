#include "interact/grab_takedown.h"
#include "interact/throwing.h"

#include <windows.h>

#include <cmath>
#include <string>
#include <algorithm>
#include <vector>
#include <cstring>

#include "body/sam_hands.h"
#include "comfort/comfort.h"
#include "core/mod.h"
#include "core/ue_reflect.h"
#include "core/xr_math.h"
#include "debug/debug_menu.h"
#include "diagnostics/log.h"
#include "gestures/gestures.h"
#include "input/action_map.h"
#include "input/buttons.h"
#include "input/xr_session.h"
#include "interact/bodies.h"
#include "weapons/weapons.h"

namespace scctvr::camera {
bool WorldToTracking(const xrmath::Vec3& world, xrmath::Vec3& xrPos);
bool TrackingToWorld(const xrmath::Vec3& xrPos, xrmath::Vec3& world);
bool CallFunction(uintptr_t object, uintptr_t function, void* parms);
void FollowView(uintptr_t actor);  // 7z.
}

namespace scctvr::takedown {
namespace {

bool g_knife = false;
bool g_gripWas = false;
DWORD g_grabSince = 0, g_cooldownUntil = 0;
xrmath::Vec3 g_lastRel{};
double g_lastT = 0;
std::string g_lastState;

// The knife's sheath: the right breast, in the head frame (x right, y up, -z forward; metres).
bool AtRightBreast(const xrmath::Vec3& r) { return r.x > 0.02 && r.x < 0.30 && r.y > -0.55 && r.y < -0.15 && r.z > -0.28 && r.z < 0.14; }

double Now() {
  static LARGE_INTEGER freq{};
  if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
  LARGE_INTEGER q;
  QueryPerformanceCounter(&q);
  return double(q.QuadPart) / freq.QuadPart;
}

// The game's own knife (PLAYTEST-5p: "give me ... the knife model from the actual game"). Recon: the level has an
// EKnife ("EKnife1", static mesh Equipment_SAM.Knife_SAM_01) based on Sam and attached to his bone "tagKnifeAway"
// (sheathed). Drawn, it's detached (Actor.DetachFromBone) and moved into the right fist each tick (SetLocation /
// SetRotation, natives through ProcessEvent); put away, it's attached back to "tagKnifeAway".
struct GameKnife {
  bool tried = false;
  uintptr_t setLocation = 0, setRotation = 0, attach = 0, detach = 0;
  int offBase = -1, offLocation = -1, offPawn = -1, offRotation = -1;
  int32_t sheathBone = -1;
  uintptr_t knife = 0, pawn = 0;
  bool out = false;
} g_gk;

uintptr_t FindKnife(uintptr_t pawn) {
  if (g_gk.pawn == pawn && (!g_gk.knife || (ue::IsLive(g_gk.knife) && ue::ObjName(ue::ObjClass(g_gk.knife)) == "EKnife"))) return g_gk.knife;  // Once per Sam.
  g_gk.knife = 0, g_gk.pawn = pawn;
  if (const uintptr_t cls = ue::FindObject("EKnife", "Class"))
    for (uintptr_t k : ue::FindInstancesOf(cls, 8))
      if (ue::Read<uintptr_t>(k + g_gk.offBase) == pawn) g_gk.knife = k;
  LOG_I("takedown", "game knife: %s", g_gk.knife ? ue::ObjName(g_gk.knife).c_str() : "none (stand-in knife)");
  return g_gk.knife;
}

// Places the game's knife in the right fist; false if it isn't available (the stand-in knife is drawn then).
// 7p: the knife adjustment (like the guns', weapons::OnPlayerTick): its pose frozen while the hand finds its place, and
// the hand's default knife frame and the knife's last pose (world), to work the saved values out from.
xrmath::Vec3 Plus(const xrmath::Vec3& a, const xrmath::Vec3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
struct KnifePose {
  xrmath::Vec3 loc{}, F{}, U{};
};
struct KnifeAdjust {
  bool on = false;
  xrmath::Vec3 loc{}, F{}, U{};
} g_knifeAdjust;
KnifePose g_knifeHand, g_knifeLast;  // Hand: loc = the fist, F/U = the default knife frame. Last: the knife as placed.

// 8p (user: "make sure the model grabber can pick up the knife"): the hand editor places the knife like the other items -
// body.knife_hand_* is its actor's pose in the right grip's frame (cm and a turn), used once saved (_saved); till then
// the settings' placement below (and the editor starts from where that puts it).
uintptr_t g_knifeActor = 0;
bool KnifeHandSaved() { return mod::Cfg()->GetFloat("body.knife_hand_saved", 0) > 0.5; }
void KnifeHandAdjust(xrmath::Quat& q, xrmath::Vec3& t) {
  auto cfg = mod::Cfg();
  t = {cfg->GetFloat("body.knife_hand_x", 0) / 100, cfg->GetFloat("body.knife_hand_y", 0) / 100, cfg->GetFloat("body.knife_hand_z", 0) / 100};
  q = {cfg->GetFloat("body.knife_hand_qx", 0), cfg->GetFloat("body.knife_hand_qy", 0), cfg->GetFloat("body.knife_hand_qz", 0), cfg->GetFloat("body.knife_hand_qw", 1)};
  const double n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
  q = n > 1e-6 ? xrmath::Quat{q.x / n, q.y / n, q.z / n, q.w / n} : xrmath::Quat{0, 0, 0, 1};
}
// The rotation whose columns are x, y, z (orthonormal, right-handed).
xrmath::Quat FromCols(const xrmath::Vec3& x, const xrmath::Vec3& y, const xrmath::Vec3& z) {
  const double m00 = x.x, m11 = y.y, m22 = z.z, tr = m00 + m11 + m22;
  xrmath::Quat q;
  if (tr > 0) {
    const double s = std::sqrt(tr + 1.0) * 2;
    q = {(y.z - z.y) / s, (z.x - x.z) / s, (x.y - y.x) / s, 0.25 * s};
  } else if (m00 > m11 && m00 > m22) {
    const double s = std::sqrt(1.0 + m00 - m11 - m22) * 2;
    q = {0.25 * s, (y.x + x.y) / s, (z.x + x.z) / s, (y.z - z.y) / s};
  } else if (m11 > m22) {
    const double s = std::sqrt(1.0 + m11 - m00 - m22) * 2;
    q = {(y.x + x.y) / s, 0.25 * s, (z.y + y.z) / s, (z.x - x.z) / s};
  } else {
    const double s = std::sqrt(1.0 + m22 - m00 - m11) * 2;
    q = {(z.x + x.z) / s, (z.y + y.z) / s, 0.25 * s, (x.y - y.x) / s};
  }
  const double n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
  return {q.x / n, q.y / n, q.z / n, q.w / n};
}
// The knife actor's pose in tracking space: its X and Z axes as q's x and z (as throwing::Place reads them back).
bool KnifeTrackingPose(uintptr_t knife, xrmath::Quat& q, xrmath::Vec3& t);
// Puts the knife at a pose in tracking space (q's x / z = the actor's X / Z): through the engine and the values themselves.
void PlaceKnifeTracking(uintptr_t knife, const xrmath::Quat& q, const xrmath::Vec3& t);

// 9c (user: "The tarp cutting tanks the framerate"; the log: the headset fell to 40-50 fps only while the knife was in
// the tarp, the game's own frame time unchanged, and the cut kept being "no longer offered" and offered again): the
// knife actor, moved into the fist every tick, touched the tarp's interaction - its Touch/UnTouch took the cut out of
// the interaction list and put it back each tick. Out of its sheath the knife collides with nothing
// (Actor.SetCollision(false, false, false)); back in, its own collision is put back.
struct KnifeCollision {
  bool tried = false;
  uintptr_t fn = 0;
  int arg[3] = {-1, -1, -1};
  int word[3] = {-1, -1, -1};
  uint32_t mask[3] = {};
  bool was[3] = {}, off = false;
} g_kc;
void SetKnifeCollision(uintptr_t knife, bool off) {
  if (!g_kc.tried) {
    g_kc.tried = true;
    g_kc.fn = ue::FindObject("SetCollision", "Function", "Actor");
    const char* const params[3] = {"NewColActors", "NewBlockActors", "NewBlockPlayers"};
    const char* const props[3] = {"bCollideActors", "bBlockActors", "bBlockPlayers"};
    std::vector<int> bools;  // 9c (the log: none of those names in this game): else its first three bool parameters, in order.
    for (int i = 0, n = ue::ObjectCount(); g_kc.fn && i < n; ++i)
      if (const uintptr_t p = ue::ObjectAt(i); p && ue::ObjOuter(p) == g_kc.fn) {
        for (int k = 0; k < 3; ++k)
          if (ue::ObjName(p) == params[k]) g_kc.arg[k] = ue::PropertyOffset(p);
        if (ue::ObjName(ue::ObjClass(p)) == "BoolProperty" && ue::ObjName(p) != "ReturnValue") bools.push_back(ue::PropertyOffset(p));
      }
    std::sort(bools.begin(), bools.end());
    for (int k = 0; k < 3 && k < static_cast<int>(bools.size()); ++k)
      if (g_kc.arg[k] < 0) g_kc.arg[k] = bools[k];
    for (int k = 0; k < 3; ++k)
      if (const uintptr_t prop = ue::FindProperty("Actor", props[k]))
        g_kc.word[k] = ue::PropertyOffset(prop), g_kc.mask[k] = ue::Read<uint32_t>(prop + ue::GetLayout().propOffset + 0x10);
    LOG_I("takedown", "knife collision: SetCollision %s (+%d +%d +%d), flags +%d/%X +%d/%X +%d/%X", g_kc.fn ? "ok" : "MISSING", g_kc.arg[0],
          g_kc.arg[1], g_kc.arg[2], g_kc.word[0], g_kc.mask[0], g_kc.word[1], g_kc.mask[1], g_kc.word[2], g_kc.mask[2]);
  }
  static uintptr_t lastKnife = 0;
  if (knife != lastKnife) lastKnife = knife, g_kc.off = false;  // A new level's knife starts with its own collision.
  // 9d (Engine.u: this game's SetCollision has one parameter, NewUseCollision, and the actor one switch, bUseCollision - the
  // three flags looked for above don't exist, so nothing was ever switched): through that switch. Off while drawn also
  // keeps the knife out of the collision hash while it's placed by hand.
  if (off == g_kc.off || !ue::IsLive(knife)) return;
  static bool was = true;
  if (off) was = throwing::ActorCollides(knife);
  if (throwing::SetActorCollision(knife, off ? false : was)) {
    g_kc.off = off;
    LOG_I("takedown", "knife collision %s", off ? "off (drawn)" : was ? "back on (sheathed)" : "left off (sheathed: it was off)");
    return;
  }
  if (!g_kc.fn) return;
  for (int k = 0; k < 3; ++k)
    if (g_kc.arg[k] < 0 || g_kc.arg[k] > 60) return;
  if (off)
    for (int k = 0; k < 3; ++k) g_kc.was[k] = g_kc.word[k] >= 0 && g_kc.mask[k] && (ue::Read<uint32_t>(knife + g_kc.word[k]) & g_kc.mask[k]);
  alignas(8) uint8_t parms[64] = {};
  for (int k = 0; k < 3; ++k) {
    const uint32_t v = off ? 0u : (g_kc.was[k] ? 1u : 0u);
    memcpy(parms + g_kc.arg[k], &v, sizeof v);
  }
  camera::CallFunction(knife, g_kc.fn, parms);
  g_kc.off = off;
  LOG_I("takedown", "knife collision %s", off ? "off (drawn)" : "back as it was (sheathed)");
}

bool HoldGameKnife(uintptr_t controller, bool drawn) {
  if (!g_gk.tried) {
    g_gk.tried = true;
    g_gk.setLocation = ue::FindObject("SetLocation", "Function", "Actor");
    g_gk.setRotation = ue::FindObject("SetRotation", "Function", "Actor");
    g_gk.attach = ue::FindObject("AttachToBone", "Function", "Actor");
    g_gk.detach = ue::FindObject("DetachFromBone", "Function", "Actor");
    g_gk.offBase = ue::OffsetOf("Actor", "Base");
    g_gk.offLocation = ue::OffsetOf("Actor", "Location");
    g_gk.offRotation = ue::OffsetOf("Actor", "Rotation");
    g_gk.offPawn = ue::OffsetOf("Controller", "Pawn");
    for (int i = 0, n = ue::NameCount(); i < n && g_gk.sheathBone < 0; ++i)
      if (ue::NameOf(i) == "tagKnifeAway") g_gk.sheathBone = i;
  }
  if (!g_gk.setLocation || !g_gk.setRotation || !g_gk.attach || !g_gk.detach || g_gk.offBase < 0 || g_gk.offPawn < 0) return false;
  const uintptr_t pawn = ue::Read<uintptr_t>(controller + g_gk.offPawn);
  const uintptr_t knife = pawn ? FindKnife(pawn) : 0;
  if (!knife) return false;
  if (!drawn) {
    if (g_gk.out && g_gk.sheathBone >= 0) {  // Back in its sheath on Sam's chest.
      struct {
        uintptr_t attachment;
        int32_t bone, dummy, channel, daSource, daTarget, daTransition;
        float relPos[3];
        int32_t relRot[3];
        uint32_t ret;
      } p{knife, g_gk.sheathBone, 0, 0, 0, 0, 0, {0, 0, 0}, {0, 0, 0}, 0};
      SetKnifeCollision(knife, false);
      camera::CallFunction(pawn, g_gk.attach, &p);
      g_gk.out = false;
    }
    return true;
  }
  if (!g_gk.out) {
    struct {
      uintptr_t attachment;
      uint32_t ret;
    } p{knife, 0};
    camera::CallFunction(pawn, g_gk.detach, &p);
    SetKnifeCollision(knife, true);
    g_gk.out = true;
  }
  // The fist and where the hand points, in the world (two mapped points give the direction).
  const xr::HeadPose& aim = xr::Hand(input::kRight).aim;
  const xr::HeadPose& grip = xr::Hand(input::kRight).grip;
  if (!aim.valid || !grip.valid) return true;
  g_knifeActor = knife;
  if (KnifeHandSaved() && !g_knifeAdjust.on) {  // 8p: as placed in the hand editor.
    xrmath::Quat aq;
    xrmath::Vec3 at;
    KnifeHandAdjust(aq, at);
    PlaceKnifeTracking(knife, xrmath::Mul(grip.orientation, aq), Plus(grip.position, xrmath::Rotate(grip.orientation, at)));
    return true;
  }
  // PLAYTEST-5r ("its angle is wrong. Should be facing the direction my controller is like the placeholder"): the full
  // orientation of the hand (forward and up, mapped into the world by pairs of points), then the knife model's own axes
  // are matched to it: body.knife_blade_axis is the model axis along its blade, body.knife_up_axis the one pointing up
  // from the back of the hand (both live settings: x, -x, y, -y, z, -z), and the rotator is taken from that basis.
  const xrmath::Vec3 fo = xrmath::Rotate(aim.orientation, {0, 0, -0.1}), uo = xrmath::Rotate(aim.orientation, {0, 0.1, 0});
  const xrmath::Vec3 tipF{grip.position.x + fo.x, grip.position.y + fo.y, grip.position.z + fo.z};
  const xrmath::Vec3 tipU{grip.position.x + uo.x, grip.position.y + uo.y, grip.position.z + uo.z};
  xrmath::Vec3 a, bf, bu;
  if (!camera::TrackingToWorld(grip.position, a) || !camera::TrackingToWorld(tipF, bf) || !camera::TrackingToWorld(tipU, bu)) return true;
  xrmath::Vec3 F = xrmath::Normalize(xrmath::Sub(bf, a));
  xrmath::Vec3 U = xrmath::Normalize(xrmath::Sub(bu, a));
  U = xrmath::Normalize(xrmath::Sub(U, xrmath::Scale(F, xrmath::Dot(U, F))));  // Square to F.
  {  // PLAYTEST-5r (screenshot: Sam's knife leaned ~30 deg right of the stand-in): a fine turn in the hand's frame, live
     // (body.knife_yaw_deg about the hand's up, knife_pitch_deg about its right, knife_roll_deg about its forward).
    auto spin = [](const xrmath::Vec3& v, const xrmath::Vec3& k, double deg) {  // Rodrigues: v about unit axis k.
      const double t = deg * xrmath::kPi / 180.0, c = std::cos(t), s = std::sin(t);
      const xrmath::Vec3 kxv = xrmath::Cross(k, v);
      const double kd = xrmath::Dot(k, v) * (1 - c);
      return xrmath::Vec3{v.x * c + kxv.x * s + k.x * kd, v.y * c + kxv.y * s + k.y * kd, v.z * c + kxv.z * s + k.z * kd};
    };
    auto cfg = mod::Cfg();
    const double yawDeg = cfg->GetFloat("body.knife_yaw_deg", -30), pitchDeg = cfg->GetFloat("body.knife_pitch_deg", 0),
                 rollDeg = cfg->GetFloat("body.knife_roll_deg", 0);
    const xrmath::Vec3 Rh = xrmath::Cross(U, F);
    F = spin(F, U, yawDeg);
    const xrmath::Vec3 Rh2 = spin(Rh, U, yawDeg);
    F = spin(F, Rh2, pitchDeg), U = spin(U, Rh2, pitchDeg);
    U = spin(U, F, rollDeg);
  }

  // 7p (user: "add the hand placement readjustment to the knife"): the knife's saved turn in its own frame
  // (body.knife_adjust_qx..qw, set by the adjustment below), after the settings' turn; its place stays in the default
  // frame (body.knife_back/up/right_cm, which the adjustment rewrites). While adjusting, it's held where it was.
  const xrmath::Vec3 Fd = F, Ud = U, Wd = xrmath::Cross(F, U);
  {
    auto cfg = mod::Cfg();
    xrmath::Quat q{cfg->GetFloat("body.knife_adjust_qx", 0), cfg->GetFloat("body.knife_adjust_qy", 0), cfg->GetFloat("body.knife_adjust_qz", 0),
                   cfg->GetFloat("body.knife_adjust_qw", 1)};
    const double n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    q = n > 1e-6 ? xrmath::Quat{q.x / n, q.y / n, q.z / n, q.w / n} : xrmath::Quat{0, 0, 0, 1};
    const xrmath::Vec3 lf = xrmath::Rotate(q, {1, 0, 0}), lu = xrmath::Rotate(q, {0, 1, 0});
    F = Plus(Plus(xrmath::Scale(Fd, lf.x), xrmath::Scale(Ud, lf.y)), xrmath::Scale(Wd, lf.z));
    U = Plus(Plus(xrmath::Scale(Fd, lu.x), xrmath::Scale(Ud, lu.y)), xrmath::Scale(Wd, lu.z));
  }
  g_knifeHand = {a, Fd, Ud};
  if (g_knifeAdjust.on) F = g_knifeAdjust.F, U = g_knifeAdjust.U;

  auto axis = [](const std::string& a) -> int { return a == "x" ? 1 : a == "-x" ? -1 : a == "y" ? 2 : a == "-y" ? -2 : a == "z" ? 3 : -3; };
  const int bladeAx = axis(mod::Cfg()->GetEnum("body.knife_blade_axis", "-z")), upAx = axis(mod::Cfg()->GetEnum("body.knife_up_axis", "x"));
  xrmath::Vec3 ax[3] = {{0, 0, 0}, {0, 0, 0}, {0, 0, 0}};  // The knife's X, Y, Z in the world.
  ax[std::abs(bladeAx) - 1] = xrmath::Scale(F, bladeAx > 0 ? 1 : -1);
  ax[std::abs(upAx) - 1] = xrmath::Scale(U, upAx > 0 ? 1 : -1);
  const int third = 6 - std::abs(bladeAx) - std::abs(upAx);  // The remaining axis: X = Y x Z, Y = Z x X, Z = X x Y.
  if (third >= 1 && third <= 3) {
    ax[third - 1] = third == 1 ? xrmath::Cross(ax[1], ax[2]) : third == 2 ? xrmath::Cross(ax[2], ax[0]) : xrmath::Cross(ax[0], ax[1]);
  }
  const double yaw = std::atan2(ax[0].y, ax[0].x), pitch = std::atan2(ax[0].z, std::hypot(ax[0].x, ax[0].y));
  const xrmath::Vec3 ya{-std::sin(yaw), std::cos(yaw), 0};  // Y axis of (pitch, yaw, roll 0).
  const double roll = std::atan2(xrmath::Dot(ax[2], ya), xrmath::Dot(ax[1], ya));
  struct {
    float loc[3];
    uint32_t noCheck, ret;
  } lp{{0, 0, 0}, 1, 0};
  {  // PLAYTEST-5r ("the knife model is way too far. The handle needs to be closer to the controller"): the model's origin
     // isn't its handle, so it's shifted in the hand's frame (live: back along the hand, up, right; centimetres).
    auto cfg = mod::Cfg();
    const double back = cfg->GetFloat("body.knife_back_cm", 10), up = cfg->GetFloat("body.knife_up_cm", 0), right = cfg->GetFloat("body.knife_right_cm", 0);
    const xrmath::Vec3 Rt = xrmath::Cross(Ud, Fd);  // Right (UE: Y = Z x X), of the default frame (7p).
    lp.loc[0] = static_cast<float>(a.x - Fd.x * back + Ud.x * up + Rt.x * right);
    lp.loc[1] = static_cast<float>(a.y - Fd.y * back + Ud.y * up + Rt.y * right);
    lp.loc[2] = static_cast<float>(a.z - Fd.z * back + Ud.z * up + Rt.z * right);
    if (g_knifeAdjust.on) lp.loc[0] = float(g_knifeAdjust.loc.x), lp.loc[1] = float(g_knifeAdjust.loc.y), lp.loc[2] = float(g_knifeAdjust.loc.z);
    g_knifeLast = {{lp.loc[0], lp.loc[1], lp.loc[2]}, F, U};
  }
  struct {
    int32_t rot[3];  // Pitch, Yaw, Roll
    uint32_t ret;
  } rp{{xrmath::ToUnits(pitch), xrmath::ToUnits(yaw), xrmath::ToUnits(roll)}, 0};
  camera::CallFunction(knife, g_gk.setLocation, &lp);
  camera::CallFunction(knife, g_gk.setRotation, &rp);
  // 5r: SetLocation never moved it (it stayed where it came off Sam: blocked, probably by its collision), so its
  // Location and Rotation are written directly too.
  float* kl = reinterpret_cast<float*>(knife + g_gk.offLocation);
  if (!throwing::ActorCollides(knife)) kl[0] = lp.loc[0], kl[1] = lp.loc[1], kl[2] = lp.loc[2];  // 9d (see throwing::ActorCollides).
  if (g_gk.offRotation >= 0) {
    int32_t* kr = reinterpret_cast<int32_t*>(knife + g_gk.offRotation);
    kr[0] = rp.rot[0], kr[1] = rp.rot[1], kr[2] = rp.rot[2];
  }
  camera::FollowView(knife);  // 7z: stays in the fist while Sam moves.
  static DWORD lastLog = 0;  // Recon (5q): did it move, is it hidden?
  if (GetTickCount() - lastLog > 1500) {
    lastLog = GetTickCount();
    const float kx = ue::Read<float>(knife + g_gk.offLocation), ky = ue::Read<float>(knife + g_gk.offLocation + 4),
                kz = ue::Read<float>(knife + g_gk.offLocation + 8);
    LOG_I("takedown", "game knife %s at (%.0f, %.0f, %.0f), wanted (%.0f, %.0f, %.0f), hidden %d, base %s", ue::ObjName(knife).c_str(), kx,
          ky, kz, a.x, a.y, a.z, (ue::Read<uint32_t>(knife + 0x30) & 0x80) ? 1 : 0, ue::ObjName(ue::Read<uintptr_t>(knife + g_gk.offBase)).c_str());
  }
  return true;
}

bool KnifeTrackingPose(uintptr_t knife, xrmath::Quat& q, xrmath::Vec3& t) {
  if (!knife || g_gk.offLocation < 0 || g_gk.offRotation < 0) return false;
  const xrmath::Vec3 loc{ue::Read<float>(knife + g_gk.offLocation), ue::Read<float>(knife + g_gk.offLocation + 4), ue::Read<float>(knife + g_gk.offLocation + 8)};
  const int32_t* r = reinterpret_cast<const int32_t*>(knife + g_gk.offRotation);
  const double p = xrmath::ToRadians(r[0]), y = xrmath::ToRadians(r[1]), ro = xrmath::ToRadians(r[2]);
  const double sp = std::sin(p), cp = std::cos(p), sy = std::sin(y), cy = std::cos(y), sr = std::sin(ro), cr = std::cos(ro);
  const xrmath::Vec3 X{cp * cy, cp * sy, sp}, Z{-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp};  // UE's rotation matrix.
  xrmath::Vec3 o, ox, oz;
  if (!camera::WorldToTracking(loc, o) || !camera::WorldToTracking(Plus(loc, xrmath::Scale(X, 10)), ox) ||
      !camera::WorldToTracking(Plus(loc, xrmath::Scale(Z, 10)), oz))
    return false;
  const xrmath::Vec3 x = xrmath::Normalize(xrmath::Sub(ox, o));
  xrmath::Vec3 z = xrmath::Normalize(xrmath::Sub(oz, o));
  z = xrmath::Normalize(xrmath::Sub(z, xrmath::Scale(x, xrmath::Dot(z, x))));
  q = FromCols(x, xrmath::Cross(z, x), z), t = o;
  return true;
}

void PlaceKnifeTracking(uintptr_t knife, const xrmath::Quat& q, const xrmath::Vec3& t) {
  const xrmath::Vec3 fx = xrmath::Rotate(q, {0.1, 0, 0}), fz = xrmath::Rotate(q, {0, 0, 0.1});
  xrmath::Vec3 w, wx, wz;
  if (!camera::TrackingToWorld(t, w) || !camera::TrackingToWorld(Plus(t, fx), wx) || !camera::TrackingToWorld(Plus(t, fz), wz)) return;
  const xrmath::Vec3 X = xrmath::Normalize(xrmath::Sub(wx, w)), Z = xrmath::Normalize(xrmath::Sub(wz, w));
  const double pitch = std::atan2(X.z, std::hypot(X.x, X.y)), yaw = std::atan2(X.y, X.x);
  const double sp = std::sin(pitch), cp = std::cos(pitch), sy = std::sin(yaw), cy = std::cos(yaw);
  const xrmath::Vec3 Y0{-sy, cy, 0}, Z0{-sp * cy, -sp * sy, cp};
  const double roll = std::atan2(xrmath::Dot(Z, Y0), xrmath::Dot(Z, Z0));
  struct {
    float loc[3];
    uint32_t noCheck, ret;
  } lp{{float(w.x), float(w.y), float(w.z)}, 1, 0};
  struct {
    int32_t rot[3];
    uint32_t ret;
  } rp{{xrmath::ToUnits(pitch), xrmath::ToUnits(yaw), xrmath::ToUnits(roll)}, 0};
  camera::CallFunction(knife, g_gk.setLocation, &lp);
  camera::CallFunction(knife, g_gk.setRotation, &rp);
  float* kl = reinterpret_cast<float*>(knife + g_gk.offLocation);
  if (!throwing::ActorCollides(knife)) kl[0] = lp.loc[0], kl[1] = lp.loc[1], kl[2] = lp.loc[2];  // 9d (see throwing::ActorCollides).
  if (g_gk.offRotation >= 0) memcpy(reinterpret_cast<void*>(knife + g_gk.offRotation), rp.rot, sizeof rp.rot);
  g_knifeLast.loc = w;
  camera::FollowView(knife);
}

}  // namespace

// --- 7d swings (user: "if the player holds grip and swings at a person it triggers the punch and if the player is
// holding a knife and swings at person it triggers the knife kill. Don't lock sam into any of the animations
// associated with them, as soon as he does them let him continue moving"). Recon (udump UDUMP_FUNCS): the game's own
// close attack is s_ShortRangeAttack, entered from walking by Fire (lethal: the knife) or Alt-fire (a knock-out) with
// a guard in reach (EPlayerController.CheckAttack, m_AttackTarget); its BeginState reads bFire. Once the guard is down
// (out cold, dead, or limp in Havok) the controller is sent back to s_PlayerWalking (Object.GotoState).
struct Melee {
  bool tried = false;
  int level = -1, list = -1, next = -1, pawn = -1, location = -1, health = -1, npcController = -1, physics = -1, target = -1;
  uintptr_t gotoState = 0;
  int32_t walkingName = -1, attackName = -1;  // s_PlayerWalking, s_ShortRangeAttack.
  int fire = -1;                               // Controller.bFire (the attack's BeginState reads it: lethal or not).
  uintptr_t victim = 0;  // The guard struck at (m_AttackTarget, or the nearest one).
  DWORD releaseUntil = 0;
} g_melee;

void ResolveMelee() {
  if (g_melee.tried) return;
  g_melee.tried = true;
  g_melee.level = ue::OffsetOf("Actor", "Level"), g_melee.list = ue::OffsetOf("LevelInfo", "ControllerList");
  g_melee.next = ue::OffsetOf("Controller", "nextController"), g_melee.pawn = ue::OffsetOf("Controller", "Pawn");
  g_melee.location = ue::OffsetOf("Actor", "Location"), g_melee.health = ue::OffsetOf("Pawn", "Health");
  g_melee.npcController = ue::OffsetOf("Pawn", "Controller"), g_melee.physics = ue::OffsetOf("Actor", "Physics");
  g_melee.target = ue::OffsetOf("EPlayerController", "m_AttackTarget");
  g_melee.gotoState = ue::FindObject("GotoState", "Function", "Object");
  g_melee.fire = ue::OffsetOf("Controller", "bFire");
  for (int i = 0, n = ue::NameCount(); i < n && (g_melee.walkingName < 0 || g_melee.attackName < 0); ++i) {
    const std::string& nm = ue::NameOf(i);
    if (nm == "s_PlayerWalking") g_melee.walkingName = i;
    else if (nm == "s_ShortRangeAttack") g_melee.attackName = i;
  }
  LOG_I("takedown", "swing attacks: m_AttackTarget +0x%X, bFire +0x%X, GotoState %s, s_PlayerWalking name %d, s_ShortRangeAttack name %d",
        g_melee.target, g_melee.fire, g_melee.gotoState ? "ok" : "MISSING", g_melee.walkingName, g_melee.attackName);
}

bool Down(uintptr_t p) {  // Out cold, dead or a ragdoll.
  if (!p || !ue::IsLive(p)) return true;
  if (g_melee.physics >= 0 && ue::Read<uint8_t>(p + g_melee.physics) == 11) return true;
  if (g_melee.health >= 0 && ue::Read<int32_t>(p + g_melee.health) <= 0) return true;
  const uintptr_t c = g_melee.npcController >= 0 ? ue::Read<uintptr_t>(p + g_melee.npcController) : 0;
  const std::string st = c ? comfort::LiveState(c) : "";
  return st.find("Unconscious") != std::string::npos || st.find("Dead") != std::string::npos || st.find("Dying") != std::string::npos ||
         st.find("KnockedOut") != std::string::npos || st.find("Knocked") != std::string::npos;  // 8k.
}

// The nearest standing guard within `range` cm of Sam.
uintptr_t NearestGuard(uintptr_t controller, double range) {
  if (g_melee.list < 0 || g_melee.pawn < 0 || g_melee.location < 0) return 0;
  const uintptr_t sam = ue::Read<uintptr_t>(controller + g_melee.pawn), level = ue::Read<uintptr_t>(controller + g_melee.level);
  if (!sam || !level) return 0;
  const float* s = reinterpret_cast<const float*>(sam + g_melee.location);
  uintptr_t best = 0;
  double bestD = range;
  uintptr_t c = ue::Read<uintptr_t>(level + g_melee.list);
  for (int n = 0; c && n < 128; ++n, c = ue::Read<uintptr_t>(c + g_melee.next)) {
    const uintptr_t p = c == controller ? 0 : ue::Read<uintptr_t>(c + g_melee.pawn);
    if (!p || p == sam || Down(p)) continue;
    const float* l = reinterpret_cast<const float*>(p + g_melee.location);
    const double d = std::sqrt((l[0] - s[0]) * (l[0] - s[0]) + (l[1] - s[1]) * (l[1] - s[1]) + (l[2] - s[2]) * (l[2] - s[2]));
    if (d < bestD) bestD = d, best = p;
  }
  return best;
}

// After a strike: once the guard is down, Sam is free to move (no waiting out the attack animation).
void ReleaseAfterStrike(uintptr_t controller, const std::string& state) {
  if (!g_melee.releaseUntil) return;
  if (GetTickCount() > g_melee.releaseUntil) {
    LOG_I("takedown", "strike: the guard isn't down after 3 s; Sam left to the game (%s)", state.c_str());
    g_melee.releaseUntil = 0, g_melee.victim = 0;
    return;
  }
  if (!g_melee.victim && g_melee.target >= 0) g_melee.victim = ue::Read<uintptr_t>(controller + g_melee.target);
  if (!g_melee.victim || !Down(g_melee.victim)) return;
  g_melee.releaseUntil = 0;
  if (state == "s_PlayerWalking" || !g_melee.gotoState || g_melee.walkingName < 0 ||
      !mod::Cfg()->GetBool("input.strike_release", true)) {
    LOG_I("takedown", "strike landed (%s down); Sam %s", ue::ObjName(g_melee.victim).c_str(), state.c_str());
    return;
  }
  struct {
    int32_t newState, label;
  } p{g_melee.walkingName, 0};
  camera::CallFunction(controller, g_melee.gotoState, &p);
  LOG_I("takedown", "strike landed (%s down): %s -> %s, Sam moves on", ue::ObjName(g_melee.victim).c_str(), state.c_str(),
        comfort::LiveState(controller).c_str());
  g_melee.victim = 0;
}

// 8l (user: "disable sam automatically picking up guards when I stab or knock out people"): the game's close attack
// (s_ShortRangeAttack) ends by carrying the body (s_Carry) or holding the guard (s_Grab). For 5 s after a strike of the
// mod's, a carry is put down at once (the game's own drop: Interaction) and a hold let go (back to walking).
DWORD g_strikeAt = 0;
bool g_strikeHeld = false;  // The strike was the held guard's knock-out: he was held on purpose, only a carry after is dropped.
// 9b (user: "when I kill a guard with a knife if I keep holding the knife sam seems to auto pick up the guard"): the watch
// ended 5 s after the strike and dropped once - a knife still held past that, or a drop tapped while the pickup was
// still starting, left Sam carrying him. Now it lasts while the knife is held (and 2 s after it's put away), and a
// carry is put down again every 0.6 s until Sam really isn't carrying.
DWORD g_knifeAwayAt = 0;
void NoPickupAfterStrike(uintptr_t controller, const std::string& state) {
  if (!g_strikeAt) return;
  const DWORD now = GetTickCount();
  if (g_knife) g_knifeAwayAt = 0;
  else if (!g_knifeAwayAt) g_knifeAwayAt = now;
  const bool watching = now - g_strikeAt < 5000 || g_knife || (g_knifeAwayAt && now - g_knifeAwayAt < 2000);
  if (!watching || !mod::Cfg()->GetBool("input.strike_no_pickup", true)) return g_strikeAt = 0, g_knifeAwayAt = 0, void();
  static DWORD lastDrop = 0;
  // 9c (user's clip: a knife stab, "sam picks them up and immediately puts them back down ... stop sam from even picking
  // them up automatically in the first place"; the log: the guard was down while Sam was still walking - so the release at
  // the strike had nothing to end - then the game's s_ShortRangeAttack ran and ended in s_Carry 1.9 s later): while the
  // attack plays with its guard already down, Sam is sent back to walking (input.strike_end_ms after the strike), so the
  // carry never starts.
  if (state == "s_ShortRangeAttack" && !g_strikeHeld && g_melee.gotoState && g_melee.walkingName >= 0 &&
      now - g_strikeAt >= static_cast<DWORD>(mod::Cfg()->GetFloat("input.strike_end_ms", 250))) {
    const uintptr_t victim = g_melee.target >= 0 ? ue::Read<uintptr_t>(controller + g_melee.target) : 0;
    if (!victim || Down(victim)) {
      struct {
        int32_t newState, label;
      } p{g_melee.walkingName, 0};
      camera::CallFunction(controller, g_melee.gotoState, &p);
      LOG_I("takedown", "strike: the attack ended with the guard down - no pick-up (%s)", comfort::LiveState(controller).c_str());
      return;
    }
  }
  if (state == "s_Carry") {
    if (now - lastDrop < 600) return;
    lastDrop = now;
    buttons::Tap("interact");
    LOG_I("takedown", "strike: the game picked the body up - put down (Interaction)");
  } else if (!g_strikeHeld && (state == "s_Grab" || state == "s_GrabTargeting") && g_melee.gotoState && g_melee.walkingName >= 0) {
    struct {
      int32_t newState, label;
    } p{g_melee.walkingName, 0};
    camera::CallFunction(controller, g_melee.gotoState, &p);
    LOG_I("takedown", "strike: the game took hold of the guard - let go (%s)", comfort::LiveState(controller).c_str());
    g_strikeAt = 0;
  }
}

double g_lastRelT[2] = {0, 0};
xrmath::Vec3 g_lastRelH[2]{};

bool KnifeDrawn() { return g_knife; }
uintptr_t KnifeActor() { return g_knifeActor; }  // 9b
bool GuardDown(uintptr_t pawn) { ResolveMelee(); return Down(pawn); }
bool KnifeAdjusting() { return g_knifeAdjust.on; }

void OnPlayerTick(uintptr_t controller, const bool grips[2], bool adjustHeld, bool adjustTap) {
  auto cfg = mod::Cfg();
  if (!cfg->GetBool("input.grab_takedowns", true)) {
    g_knife = false;
    return;
  }
  const std::string& state = comfort::LiveState(controller);
  if (state != g_lastState) {
    if (state == "s_Grab" && !comfort::IsHoldingState(g_lastState)) g_grabSince = GetTickCount();
    g_lastState = state;
  }
  const xr::HeadPose& head = xr::Head();
  const xr::HeadPose& rh = xr::Hand(input::kRight).grip;
  const double t = Now();

  // The knife: right grip pressed at the right breast draws it; letting go of the grip puts it away.
  const bool grip = grips[input::kRight];
  if (head.valid && rh.valid) {
    const xrmath::Vec3 rel = gestures::HeadRelative(head.orientation, head.position, rh.position);
    if (grip && !g_gripWas && AtRightBreast(rel)) {
      g_knife = true;
      xr::Pulse(input::kRight, 0.5f, 0.06f);
      LOG_I("takedown", "knife drawn (right breast)");
    }
    // A strike: the right hand, grip held, driven forward faster than 1.4 m/s out in front of the face.
    const double dt = t - g_lastT;
    // 8l: not with the pistol in that hand (a quick aim isn't a punch).
    if (state == "s_Grab" && grip && !weapons::Holding(input::kRight) && g_lastT > 0 && dt > 0 && dt < 0.1 && GetTickCount() - g_grabSince > 1000 &&
        GetTickCount() > g_cooldownUntil) {
      const double forward = -(rel.z - g_lastRel.z) / dt;
      if (forward > cfg->GetFloat("input.strike_speed_mps", 1.4) && rel.z < -0.25) {
        buttons::Tap(g_knife ? "fire" : "alt_fire");  // The game's lethal (Fire) or non-lethal (Alt-fire) attack.
        g_cooldownUntil = GetTickCount() + 1500;
        xr::Pulse(input::kRight, 0.9f, 0.10f);
        LOG_I("takedown", "%s (hand %.1f m/s)", g_knife ? "knife kill (Fire)" : "punch: knock-out (Alt-fire)", forward);
        g_melee.victim = 0, g_melee.releaseUntil = GetTickCount() + 3000;  // 7d: free again once he's down.
        g_strikeAt = GetTickCount(), g_strikeHeld = true;
      }
    }
    g_lastRel = rel;
    g_lastT = t;
  }
  // 7d: a swing at a guard while walking - either hand's grip held (the knife in the right), driven forward fast with
  // a standing guard in reach - is the game's own close attack.
  ResolveMelee();
  // 7h ("Melee while holding guns didn't work at all"): a gun in hand puts Sam in the game's aiming state
  // (s_FirstPersonTargeting), where swings weren't looked for.
  const bool armed = weapons::Holding(0) || weapons::Holding(1);
  const bool canSwing = state == "s_PlayerWalking" || (armed && state.find("Targeting") != std::string::npos && state != "s_HOHTargeting");  // 7o: not from a pipe.
  if (head.valid && canSwing && GetTickCount() > g_cooldownUntil && cfg->GetBool("input.swing_attacks", true))
    for (int k = 0; k < 2; ++k) {
      const xr::HeadPose& hp = xr::Hand(k).grip;
      if (!hp.valid) continue;
      const xrmath::Vec3 rel = gestures::HeadRelative(head.orientation, head.position, hp.position);
      const double dt = t - g_lastRelT[k];
      const xrmath::Vec3 was = g_lastRelH[k];
      g_lastRelH[k] = rel, g_lastRelT[k] = t;
      if (!grips[k] || dt <= 0 || dt > 0.1 || bodies::Dragging(k)) continue;
      const double forward = -(rel.z - was.z) / dt;
      if (forward < cfg->GetFloat("input.swing_speed_mps", 1.6) || rel.z > -0.2) continue;
      const uintptr_t guard = NearestGuard(controller, cfg->GetFloat("input.swing_reach_m", 1.6) * 100.0);
      if (!guard) {
        LOG_D("takedown", "%s swing (%.1f m/s): no guard in reach", k == 0 ? "left" : "right", forward);
        g_cooldownUntil = GetTickCount() + 500;
        continue;
      }
      // 7h (user: "allow melee swinging with weapons being held"): with a gun in either hand the fire buttons are the
      // gun's (alt-fire is its second mode), so the game's close attack is started directly: m_AttackTarget is the guard
      // and the controller goes to s_ShortRangeAttack with bFire clear (the non-lethal strike, as with a punch).
      const bool knife = !armed && k == input::kRight && g_knife;
      const char* how = knife ? "knife attack (Fire)" : "punch (Alt-fire)";
      // 8g (user: "I stabbed someone several times and my controller vibrated like it registered but they didn't die"):
      // without a gun the swing only tapped Fire / Alt-fire, and the game starts its attack only if Sam himself faces a
      // guard within ITS reach - the buzz came either way. Every swing now starts the attack on the guard it reached,
      // the same direct way (bFire set for the knife: lethal).
      const bool direct = g_melee.target >= 0 && g_melee.gotoState && g_melee.attackName >= 0;
      if (armed || direct) {
        if (!direct) {
          LOG_D("takedown", "%s swing with a gun: the close attack isn't available", k == 0 ? "left" : "right");
          g_cooldownUntil = GetTickCount() + 500;
          continue;
        }
        *reinterpret_cast<uintptr_t*>(controller + g_melee.target) = guard;
        if (g_melee.fire >= 0) *reinterpret_cast<uint8_t*>(controller + g_melee.fire) = knife ? 1 : 0;
        struct {
          int32_t newState, label;
        } p{g_melee.attackName, 0};
        camera::CallFunction(controller, g_melee.gotoState, &p);
        how = armed ? "strike with the gun in hand (s_ShortRangeAttack)" : knife ? "knife attack (s_ShortRangeAttack, lethal)" : "punch (s_ShortRangeAttack)";
      } else {
        buttons::Tap(knife ? "fire" : "alt_fire");
      }
      g_cooldownUntil = GetTickCount() + 1200;
      g_melee.victim = guard, g_melee.releaseUntil = GetTickCount() + 3000;
      g_strikeAt = GetTickCount();
      g_strikeHeld = false;
      xr::Pulse(k, 0.9f, 0.10f);
      LOG_I("takedown", "%s swing at %s (%.1f m/s): %s%s", k == 0 ? "left" : "right", ue::ObjName(guard).c_str(), forward, how,
            armed ? (" -> " + comfort::LiveState(controller)).c_str() : "");
      break;
    }
  ReleaseAfterStrike(controller, state);
  NoPickupAfterStrike(controller, state);
  if (!grip && g_knife) {
    g_knife = false;
    LOG_I("takedown", "knife put away");
  }
  g_gripWas = grip;
  // The knife you see: the game's own (5p), or the stand-in (5o) if it isn't found.
  // 5q: the game's knife wasn't seen ("no knife at all"), so the stand-in shows whenever it's drawn too.
  // 7p: the knife adjustment. A long press of X with the knife out freezes it where it is; the hand moves to where it
  // should hold it; a short press saves that (the knife's place and turn relative to the hand). Putting it away cancels.
  if (g_knifeAdjust.on && !g_knife) {
    weapons::CancelCurl(weapons::kJobKnife);
    g_knifeAdjust = {};
    LOG_I("takedown", "knife adjustment cancelled (the knife was put away)");
  } else if (g_knifeAdjust.on && adjustTap) {
    const KnifePose& h = g_knifeHand;
    const xrmath::Vec3 W = xrmath::Cross(h.F, h.U), R = xrmath::Cross(h.U, h.F), l = xrmath::Sub(g_knifeAdjust.loc, h.loc);
    // The frozen knife's axes in the hand's default knife frame: the turn that takes that frame onto them.
    const xrmath::Vec3 f{xrmath::Dot(g_knifeAdjust.F, h.F), xrmath::Dot(g_knifeAdjust.F, h.U), xrmath::Dot(g_knifeAdjust.F, W)};
    const xrmath::Vec3 u{xrmath::Dot(g_knifeAdjust.U, h.F), xrmath::Dot(g_knifeAdjust.U, h.U), xrmath::Dot(g_knifeAdjust.U, W)};
    const xrmath::Vec3 w = xrmath::Cross(f, u);
    const double m[3][3] = {{f.x, u.x, w.x}, {f.y, u.y, w.y}, {f.z, u.z, w.z}};  // Columns: where X, Y, Z go.
    xrmath::Quat q;
    const double tr = m[0][0] + m[1][1] + m[2][2];
    if (tr > 0) {
      const double s = std::sqrt(tr + 1.0) * 2;
      q = {(m[2][1] - m[1][2]) / s, (m[0][2] - m[2][0]) / s, (m[1][0] - m[0][1]) / s, 0.25 * s};
    } else if (m[0][0] > m[1][1] && m[0][0] > m[2][2]) {
      const double s = std::sqrt(1.0 + m[0][0] - m[1][1] - m[2][2]) * 2;
      q = {0.25 * s, (m[0][1] + m[1][0]) / s, (m[0][2] + m[2][0]) / s, (m[2][1] - m[1][2]) / s};
    } else if (m[1][1] > m[2][2]) {
      const double s = std::sqrt(1.0 + m[1][1] - m[0][0] - m[2][2]) * 2;
      q = {(m[0][1] + m[1][0]) / s, 0.25 * s, (m[1][2] + m[2][1]) / s, (m[0][2] - m[2][0]) / s};
    } else {
      const double s = std::sqrt(1.0 + m[2][2] - m[0][0] - m[1][1]) * 2;
      q = {(m[0][2] + m[2][0]) / s, (m[1][2] + m[2][1]) / s, 0.25 * s, (m[1][0] - m[0][1]) / s};
    }
    auto put = [](const char* key, double v) {
      char buf[32];
      snprintf(buf, sizeof buf, "%.4f", v);
      debugmenu::SetUserSetting(key, buf);
    };
    put("body.knife_back_cm", -xrmath::Dot(l, h.F)), put("body.knife_up_cm", xrmath::Dot(l, h.U)), put("body.knife_right_cm", xrmath::Dot(l, R));
    weapons::SaveCurl(weapons::kJobKnife);  // 7v: and how open the hand is round it.
    put("body.knife_adjust_qx", q.x), put("body.knife_adjust_qy", q.y), put("body.knife_adjust_qz", q.z), put("body.knife_adjust_qw", q.w);
    xr::Pulse(input::kRight, 0.8f, 0.12f);
    LOG_I("takedown", "knife adjustment saved: back %.1f, up %.1f, right %.1f cm", -xrmath::Dot(l, h.F), xrmath::Dot(l, h.U), xrmath::Dot(l, R));
    g_knifeAdjust = {};
  } else if (g_knifeAdjust.on) {
    weapons::CurlStick(input::kRight, weapons::kJobKnife);  // 7v: the stick opens/closes the hand round it.
  } else if (!g_knifeAdjust.on && adjustHeld && g_knife && KnifeHandSaved()) {
    LOG_I("takedown", "knife adjustment: placed in the hand editor (body.knife_hand_*) - adjust it there");  // 8p.
    xr::Pulse(input::kRight, 0.2f, 0.05f);
  } else if (!g_knifeAdjust.on && adjustHeld && g_knife) {
    g_knifeAdjust = {true, g_knifeLast.loc, g_knifeLast.F, g_knifeLast.U};
    xr::Pulse(input::kRight, 0.5f, 0.3f);
    LOG_I("takedown", "knife adjustment: the knife is held still - move your hand to hold it, then tap X to save");
  }
  HoldGameKnife(controller, g_knife);
  if (g_knife) xr::ShowKnife();

  // The left hand holds the guard: drawn at Sam's left hand while he holds someone.
  if (comfort::IsHoldingState(state)) {
    xrmath::Vec3 world, xrPos;
    if (body::HandBone(controller, input::kLeft, world) && camera::WorldToTracking(world, xrPos))
      xr::SetHandOverride(input::kLeft, xrPos);
  }
}

}  // namespace scctvr::takedown

namespace scctvr::takedown {
// 8p: the knife for the hand editor's capture - the right grip's frame, the knife's pose in it (as saved, or where the
// settings' placement has it now) and its actor.
bool CaptureKnifeFrame(int hand, xrmath::Quat& baseQ, xrmath::Vec3& baseT, xrmath::Quat& adjQ, xrmath::Vec3& adjT, std::string& keys,
                       std::string& name, std::vector<uintptr_t>& actors) {
  if (hand != input::kRight || !g_knife || !g_knifeActor || !ue::IsLive(g_knifeActor)) return false;
  const xr::HeadPose& grip = xr::Hand(input::kRight).grip;
  if (!grip.valid) return false;
  baseQ = grip.orientation, baseT = grip.position;
  if (KnifeHandSaved()) {
    KnifeHandAdjust(adjQ, adjT);
  } else {
    xrmath::Quat q;
    xrmath::Vec3 t;
    if (!KnifeTrackingPose(g_knifeActor, q, t)) return false;
    const xrmath::Quat inv = xrmath::Conjugate(baseQ);
    adjQ = xrmath::Mul(inv, q), adjT = xrmath::Rotate(inv, xrmath::Sub(t, baseT));
  }
  keys = "body.knife_hand_", name = "Knife", actors = {g_knifeActor};
  return true;
}
}  // namespace scctvr::takedown
