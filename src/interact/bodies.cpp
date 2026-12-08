#include "interact/bodies.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "comfort/comfort.h"
#include "core/mod.h"
#include "core/ue_reflect.h"
#include "core/xr_math.h"
#include "debug/debug_menu.h"
#include "diagnostics/log.h"
#include "input/xr_session.h"

namespace scctvr::camera {
bool CallFunction(uintptr_t object, uintptr_t function, void* parms);
bool TrackingToWorld(const xrmath::Vec3& xrPos, xrmath::Vec3& world);
}

namespace scctvr::bodies {
namespace {

constexpr uint8_t kPhysHavokRagdoll = 11;  // Actor.EPhysics (memprobe enums Actor).
const char* const kGrabBones[] = {"B Head", "B Neck", "B L Hand", "B R Hand", "B L Foot", "B R Foot", "B Pelvis", "B Spine1"};
// 6a: the ragdoll's parts (ApplyHavokImpulse's index), from the game's own hit reaction: a native switch on the
// P_ body-part enum (P_Head, P_LBody, P_LUpperArm ... P_RFoot) pushes these parts for each hit zone (Head 4,3,2,1;
// Body 2,3,4; R thigh/calf/foot 5,7,9; L 6,8,10; R upper/fore/hand 11,13,15; L 12,14,16; the chest adds 0 and 1).
// The 5w-5z nudge calibration agreed where it saw anything (9 R Foot, 10 L Foot, 13/15 R arm) but missed most.
const char* const kPartBones[] = {"B Pelvis",   "B Spine",    "B Spine1",     "B Spine2",     "B Head",      "B R Thigh",
                                  "B L Thigh",  "B R Calf",   "B L Calf",     "B R Foot",     "B L Foot",    "B R UpperArm",
                                  "B L UpperArm", "B R Forearm", "B L Forearm", "B R Hand",     "B L Hand"};
constexpr int kParts = sizeof(kPartBones) / sizeof(kPartBones[0]);
int32_t g_partBones[kParts] = {};

struct Offsets {
  bool tried = false;
  int level = -1, list = -1, next = -1, pawn = -1, physics = -1, location = -1, speedCarry = -1, speedRun = -1,
      iManager = -1, interactions = -1, selected = -1, owner = -1, meshInstance = -1;
  uintptr_t impulse = 0, boneCoords = 0;
  int health = -1, controller = -1;  // 6y: settled bodies.
  uintptr_t setPhysics = 0;
  int impulseSlot = -1;  // The pawn vtable offset the ApplyHavokImpulse native calls (5v).
  int32_t bones[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
} g_off;

// 7k: one part of the grabbed (frozen) limb: its place relative to the hand, its motion per physics step, the last
// push and the mass learned from what the pushes did.
struct HoldPart {
  xrmath::Vec3 local{}, last{};
  bool have = false, pushed = false, fresh = false;
  double vel[3] = {}, imp[3] = {}, velAtPush[3] = {};
  double mass = 150.0;
};
struct Drag {
  uintptr_t body = 0;  // The ragdoll being dragged.
  int hand = -1;
  int32_t bone = -1;   // The grabbed bone (its position is pulled to the hand).
  xrmath::Vec3 lastPos{};
  bool havePos = false;
  double vel[3] = {0, 0, 0};  // Smoothed motion per tick.
  int part = -1;              // The ragdoll part pulled, chosen once per grab (its bone's motion is the one tracked).
  xrmath::Vec3 hand3{};       // The smoothed hand.
  bool haveHand = false;
  xrmath::Vec3 lastPelvis{};  // The torso follow (6b).
  bool havePelvis = false;
  double pelvisVel[3] = {0, 0, 0};
  bool haveLimb = false;      // 7d stiff limbs: the limb's bone lengths, measured at the grab.
  double limbLen[3] = {0, 0, 0};
  xrmath::Vec3 limbLast[3]{};
  bool limbHave[3] = {false, false, false};
  double limbVel[3][3] = {};
  bool haveFrozen = false;    // 7g frozen limbs: each part's place in the torso's frame at the grab, and its motion.
  xrmath::Vec3 frozen[kParts]{};
  xrmath::Vec3 partLast[kParts]{};
  bool partHave[kParts] = {};
  double partVel[kParts][3] = {};
  xrmath::Vec3 calmLast[kParts]{};  // 7i calm limbs: every part's motion per physics step.
  bool calmHave[kParts] = {};
  double calmVel[kParts][3] = {};
  bool haveGrabShape = false;     // 7j: the grabbed limb's other parts at the grab, in the hand's frame.
  HoldPart hold[3];
} g_drags[2];  // 9c (user: "allow the player to be able to grab a body with each hand"): one per hand.
Drag* g_dp = &g_drags[0];  // The one being worked on (DragTick).
bool g_gripWas[2] = {false, false};
std::string g_lastMiss;  // Why the last grip found no body (5u: nearest ragdoll and bone).
// 5v: every pawn seen in the level's controller list. A killed guard's controller is destroyed, so his body drops out
// of the list (a knocked-out one keeps his); remembered here per level, with its class to spot a reused pointer.
struct Seen {
  uintptr_t pawn, cls;
};
std::vector<Seen> g_seen;
uintptr_t g_seenLevel = 0;
float g_moveLimit = 1.f;

void Resolve() {
  if (g_off.tried) return;
  g_off.tried = true;
  g_off.level = ue::OffsetOf("Actor", "Level");
  g_off.list = ue::OffsetOf("LevelInfo", "ControllerList");
  g_off.next = ue::OffsetOf("Controller", "nextController");
  g_off.pawn = ue::OffsetOf("Controller", "Pawn");
  g_off.physics = ue::OffsetOf("Actor", "Physics");
  g_off.location = ue::OffsetOf("Actor", "Location");
  g_off.owner = ue::OffsetOf("Actor", "Owner");
  g_off.health = ue::OffsetOf("Pawn", "Health"), g_off.controller = ue::OffsetOf("Pawn", "Controller");
  g_off.setPhysics = ue::FindObject("SetPhysics", "Function", "Actor");
  g_off.speedCarry = ue::OffsetOf("EPlayerController", "m_speedCarry");
  g_off.speedRun = ue::OffsetOf("EPlayerController", "m_speedRun");
  g_off.iManager = ue::OffsetOf("PlayerController", "IManager");
  g_off.interactions = ue::OffsetOf("EInteractionManager", "Interactions");
  g_off.selected = ue::OffsetOf("EInteractionManager", "SelectedInteractions");
  g_off.impulse = ue::FindObject("ApplyHavokImpulse", "Function", "EPawn");
  // 5v: ProcessEvent skips functions with a native number (iNative 0x3EE here), so every push so far was dropped.
  // Its native body is a small thunk that reads the parameters and calls a pawn virtual: `call [edx+disp32]`
  // (FF 92). That offset is read from the thunk (UFunction.Func at +0x78) and the virtual is called directly.
  if (g_off.impulse) {
    const uintptr_t thunk = ue::Read<uintptr_t>(g_off.impulse + 0x78);
    for (int i = 0; thunk && i < 0x80; ++i)
      if (ue::Read<uint8_t>(thunk + i) == 0xFF && ue::Read<uint8_t>(thunk + i + 1) == 0x92) {
        const int32_t disp = ue::Read<int32_t>(thunk + i + 2);
        if (disp > 0 && disp < 0x1000 && disp % 4 == 0) g_off.impulseSlot = disp;
        break;
      }
  }
  g_off.meshInstance = ue::OffsetOf("Actor", "MeshInstance");
  g_off.boneCoords = ue::FindObject("GetBoneCoords", "Function", "Actor");
  std::fill(std::begin(g_partBones), std::end(g_partBones), -1);
  for (int i = 0, n = ue::NameCount(); i < n; ++i) {
    const std::string name = ue::NameOf(i);
    for (int b = 0; b < 8; ++b)
      if (name == kGrabBones[b]) g_off.bones[b] = i;
    for (int b = 0; b < kParts; ++b)
      if (name == kPartBones[b]) g_partBones[b] = i;
  }
  LOG_I("bodies", "body drag: ApplyHavokImpulse %s (pawn virtual +0x%X), GetBoneCoords %s, carry speed +0x%X", g_off.impulse ? "ok" : "MISSING", g_off.impulseSlot,
        g_off.boneCoords ? "ok" : "MISSING", g_off.speedCarry);
}

bool Bone(uintptr_t actor, int32_t bone, xrmath::Vec3& out) {
  struct {
    int32_t bone;
    uint32_t forceRefresh;
    float coords[12];
  } p{bone, 1, {}};
  if (bone < 0 || !camera::CallFunction(actor, g_off.boneCoords, &p)) return false;
  out = {p.coords[0], p.coords[1], p.coords[2]};
  return true;
}

double Dist(const xrmath::Vec3& a, const xrmath::Vec3& b) {
  return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
}


void Push(uintptr_t body, int part, const double imp[3]) {
  using ImpulseFn = void(__thiscall*)(uintptr_t self, int32_t index, const float* impulse);
  const float v[3] = {static_cast<float>(imp[0]), static_cast<float>(imp[1]), static_cast<float>(imp[2])};
  const uintptr_t vtable = ue::Read<uintptr_t>(body);
  const auto fn = reinterpret_cast<ImpulseFn>(vtable ? ue::Read<uintptr_t>(vtable + g_off.impulseSlot) : 0);
  if (fn) fn(body, part, v);
}

// The part to pull for the grabbed bone: its own, else the part whose bone is nearest it (e.g. the neck: spine2/head).
int PartFor(uintptr_t body, int32_t grabbedBone, const xrmath::Vec3& at) {
  int best = -1;
  double bestD = 35.0;  // 5z: never a far-off foot for a grabbed arm.
  for (int i = 0; i < kParts; ++i) {
    if (g_partBones[i] == grabbedBone) return i;
    xrmath::Vec3 p;
    if (g_partBones[i] < 0 || !Bone(body, g_partBones[i], p)) continue;
    const double d = Dist(p, at);
    if (d < bestD) bestD = d, best = i;
  }
  return best;
}

// 6y: a knocked-out or dead guard, ragdoll or not. ("Grabbing bodies works at complete random": a body that has lain still is
// handed back from Havok to the animation system - Physics no longer PHYS_HavokRagdoll - and wasn't counted.)
bool IsBody(uintptr_t p) {
  if (ue::Read<uint8_t>(p + g_off.physics) == kPhysHavokRagdoll) return true;
  if (g_off.health >= 0 && ue::Read<int32_t>(p + g_off.health) <= 0) return true;
  const uintptr_t c = g_off.controller >= 0 ? ue::Read<uintptr_t>(p + g_off.controller) : 0;
  if (!c) return false;
  const std::string st = comfort::LiveState(c);
  return st.find("Unconscious") != std::string::npos || st.find("Dead") != std::string::npos || st.find("Dying") != std::string::npos;
}

// Back into ragdoll physics (Actor.SetPhysics(PHYS_HavokRagdoll)) for a body that settled.
void Wake(uintptr_t body) {
  if (ue::Read<uint8_t>(body + g_off.physics) == kPhysHavokRagdoll || !g_off.setPhysics) return;
  struct {
    uint32_t physics;
  } p{kPhysHavokRagdoll};
  const uint8_t before = ue::Read<uint8_t>(body + g_off.physics);
  camera::CallFunction(body, g_off.setPhysics, &p);
  LOG_I("bodies", "%s woke: physics %u -> %u", ue::ObjName(body).c_str(), before, ue::Read<uint8_t>(body + g_off.physics));
}

void RememberPawns(uintptr_t controller) {
  const uintptr_t level = ue::Read<uintptr_t>(controller + g_off.level);
  if (level != g_seenLevel) g_seen.clear(), g_seenLevel = level;
  uintptr_t c = level ? ue::Read<uintptr_t>(level + g_off.list) : 0;
  for (int n = 0; c && n < 128; ++n, c = ue::Read<uintptr_t>(c + g_off.next)) {
    const uintptr_t p = c == controller ? 0 : ue::Read<uintptr_t>(c + g_off.pawn);
    if (p && std::none_of(g_seen.begin(), g_seen.end(), [&](const Seen& s) { return s.pawn == p; }) && g_seen.size() < 256)
      g_seen.push_back({p, ue::ObjClass(p)});
  }
}

// A Pawn (its class or a parent class). UStruct.SuperField is at +0x28 in this build (the engine's own IsA in the
// impulse native walks [class+0x28]).
bool IsPawn(uintptr_t obj) {
  uintptr_t cls = ue::ObjClass(obj);
  for (int i = 0; cls && i < 32; ++i, cls = ue::Read<uintptr_t>(cls + 0x28))
    if (ue::ObjName(cls) == "Pawn") return true;
  return false;
}

// Bodies that died before we were watching (the mod just loaded): the level's ragdoll pawns, once per level.
void ScanObjectsForBodies(uintptr_t controller) {
  static uintptr_t scannedLevel = 0;
  if (scannedLevel == g_seenLevel) return;
  scannedLevel = g_seenLevel;
  int added = 0;
  for (int i = 0, n = ue::ObjectCount(); i < n; ++i) {
    const uintptr_t o = ue::ObjectAt(i);
    if (!o || o == ue::Read<uintptr_t>(controller + g_off.pawn) || !IsPawn(o) || ue::Read<uint8_t>(o + g_off.physics) != kPhysHavokRagdoll)
      continue;
    if (std::none_of(g_seen.begin(), g_seen.end(), [&](const Seen& s) { return s.pawn == o; }) && g_seen.size() < 256)
      g_seen.push_back({o, ue::ObjClass(o)}), ++added;
  }
  LOG_I("bodies", "object scan: %d ragdoll bodies not in the controller list", added);
}

// The nearest ragdoll bone (of a body in PHYS_HavokRagdoll) within reach of the hand.
bool FindBody(uintptr_t controller, const xrmath::Vec3& hand, uintptr_t& body, int32_t& bone) {
  ScanObjectsForBodies(controller);
  const double reach = mod::Cfg()->GetFloat("input.drag_reach_m", 0.35) * 100.0;  // 7r: "slightly smaller" (was 0.5).
  double best = reach, nearestAny = 1e9;
  int ragdolls = 0;
  body = 0;
  for (const Seen& s : g_seen) {
    const uintptr_t p = s.pawn;
    if (!ue::IsLive(p) || ue::ObjClass(p) != s.cls || !IsBody(p)) continue;
    const xrmath::Vec3 loc{ue::Read<float>(p + g_off.location), ue::Read<float>(p + g_off.location + 4), ue::Read<float>(p + g_off.location + 8)};
    (void)loc;  // 5u: no prefilter by Location (a ragdoll's may stay where he fell): the bones decide.
    ++ragdolls;
    for (int b = 0; b < 8; ++b) {
      xrmath::Vec3 at;
      if (!Bone(p, g_off.bones[b], at)) continue;
      const double d = Dist(at, hand);
      nearestAny = std::min(nearestAny, d);
      if (d < best) best = d, body = p, bone = g_off.bones[b];
    }
  }
  if (!body) {  // 5u diagnostics: the nearest ragdoll at all, and how far its nearest bone was.
    char buf[160];
    snprintf(buf, sizeof buf, "nearest bone %.0f cm, %d ragdolls in the level", nearestAny, ragdolls);
    g_lastMiss = buf;
  }
  return body != 0;
}

// 7i: a push's gain, at most one physics step's full correction (more overshoots and swings back; see CalmLimbs).
double Tame(double gain) { return std::clamp(gain, 0.0, 1.0); }

// 7d (user: "if I drag a body by a limb the limb stiffens out and stays stiff when I'm dragging them. Trying to combat
// the limb wiggling"). The ragdoll's own joint stiffness is inside Havok, out of reach, so the limb is held straight by
// pushes: the other parts of the grabbed arm or leg go to their places on the line from the shoulder or hip to the hand
// (spaced by the bone lengths at the grab); parts past the grabbed one carry on along it. Parts: kPartBones.
const int kLimbs[4][3] = {{11, 13, 15}, {12, 14, 16}, {5, 7, 9}, {6, 8, 10}};  // Upper arm, forearm, hand / thigh, calf, foot.
double StiffenLimb(int part, const xrmath::Vec3& hand, double ticks, double maxSpeed, double mass, double cap, bool push) {
  int limb = -1, at = -1;
  for (int l = 0; l < 4 && limb < 0; ++l)
    for (int i = 0; i < 3; ++i)
      if (kLimbs[l][i] == part) limb = l, at = i;
  if (limb < 0 || at == 0) return 0;  // Not a limb, or held at the shoulder / hip itself.
  const int* c = kLimbs[limb];
  xrmath::Vec3 pos[3];
  for (int i = 0; i < 3; ++i)
    if (g_partBones[c[i]] < 0 || !Bone(g_dp->body, g_partBones[c[i]], pos[i])) return 0;
  if (!g_dp->haveLimb) {
    g_dp->limbLen[0] = Dist(pos[0], pos[1]), g_dp->limbLen[1] = Dist(pos[1], pos[2]);
    g_dp->limbLen[2] = limb < 2 ? 8.0 : 14.0;  // The hand / foot.
    g_dp->haveLimb = true;
    LOG_I("bodies", "stiff limb: %s, %.0f + %.0f cm", kPartBones[c[0]], g_dp->limbLen[0], g_dp->limbLen[1]);
  }
  const double cum[3] = {0, g_dp->limbLen[0], g_dp->limbLen[0] + g_dp->limbLen[1]};  // Root joint to each part.
  const xrmath::Vec3 root = pos[0];
  xrmath::Vec3 d{hand.x - root.x, hand.y - root.y, hand.z - root.z};
  const double span = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
  if (span < 2 || cum[at] < 2) return 0;
  d = {d.x / span, d.y / span, d.z / span};
  const double stiff = Tame(mod::Cfg()->GetFloat("body.drag_limb_stiffness", 1.0));  // 7i: never past one step's correction.
  double total = 0;
  for (int i = 1; i < 3; ++i) {
    // Per-part motion per physics step (as for the held part).
    const bool stepped = !g_dp->limbHave[i] || Dist(pos[i], g_dp->limbLast[i]) > 0.001;
    if (g_dp->limbHave[i] && stepped)
      for (int a = 0; a < 3; ++a) g_dp->limbVel[i][a] = 0.6 * ((&pos[i].x)[a] - (&g_dp->limbLast[i].x)[a]) + 0.4 * g_dp->limbVel[i][a];
    if (stepped) g_dp->limbLast[i] = pos[i], g_dp->limbHave[i] = true;
    if (i == at) continue;
    const double s = i < at ? cum[i] * span / cum[at] : span + (cum[i] - cum[at]);
    const xrmath::Vec3 target{root.x + d.x * s, root.y + d.y * s, root.z + d.z * s};
    double want[3] = {(target.x - pos[i].x) / ticks, (target.y - pos[i].y) / ticks, (target.z - pos[i].z) / ticks};
    const double wl = std::sqrt(want[0] * want[0] + want[1] * want[1] + want[2] * want[2]);
    if (wl > maxSpeed)
      for (double& w : want) w *= maxSpeed / wl;
    double imp[3];
    for (int a = 0; a < 3; ++a) imp[a] = stiff * mass * (want[a] - g_dp->limbVel[i][a]);
    const double len = std::sqrt(imp[0] * imp[0] + imp[1] * imp[1] + imp[2] * imp[2]);
    if (len > cap)
      for (double& v : imp) v *= cap / len;
    if (push && stiff > 0) Push(g_dp->body, c[i], imp);
    total += std::min(len, cap);
  }
  return total;
}


// 7g (user: "add a toggle to freeze limbs when dragging bodies"). Frozen: the head, arms and legs keep the pose they had
// at the grab, held in the torso's frame (pelvis to upper spine, and across the hips), so he moves as one stiff piece
// led by the held part instead of flopping. Each part is pushed toward its frozen place like the held part toward the
// hand. The torso (parts 0-3) is left to the drag; the held part follows the hand.
bool TorsoFrame(const xrmath::Vec3 p[kParts], xrmath::Vec3 axis[3]) {
  auto Sub = [](const xrmath::Vec3& a, const xrmath::Vec3& b) { return xrmath::Vec3{a.x - b.x, a.y - b.y, a.z - b.z}; };
  auto Dot = [](const xrmath::Vec3& a, const xrmath::Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; };
  xrmath::Vec3 up = Sub(p[3], p[0]), side = Sub(p[6], p[5]);
  const double ul = std::sqrt(Dot(up, up));
  if (ul < 1) return false;
  up = {up.x / ul, up.y / ul, up.z / ul};
  const double k = Dot(side, up);
  side = {side.x - up.x * k, side.y - up.y * k, side.z - up.z * k};
  const double sl = std::sqrt(Dot(side, side));
  if (sl < 1) return false;
  side = {side.x / sl, side.y / sl, side.z / sl};
  axis[0] = up, axis[1] = side, axis[2] = {up.y * side.z - up.z * side.y, up.z * side.x - up.x * side.z, up.x * side.y - up.y * side.x};
  return true;
}

// 7i (user: "no matter what settings I have the bodies still have this crazy movement when I pick them up ... make their
// limbs move calmly but still letting the player drag bodies freely"). Every push asks for the speed change that closes
// the gap in one physics step; a gain over 1 overshoots, and the next push swings back - the log had the sliders at up
// to 20x that (weight 1, limb stiffness 6) and the frozen limbs at their cap on all 13 parts every tick. So no gain
// goes past 1 (the sliders still go gentler), the limbs' own pushes have their own small cap, and the limbs are calmed:
// each part's swing relative to the pelvis is damped (body.drag_calm, the fraction taken out per step), which takes
// out the flailing without holding back the drag (the whole body still moves with the hand).

int LimbOf(int part);

// skipLimb: a limb left out (the grabbed one while it's held in its shape, 7j), or -1.
double CalmLimbs(int heldPart, double mass, bool push, int skipLimb) {
  const double calm = mod::Cfg()->GetFloat("body.drag_calm", 0.5), cap = mod::Cfg()->GetFloat("body.drag_limb_max_impulse", 250.0);
  if (calm <= 0) return 0;
  xrmath::Vec3 pos[kParts];
  for (int i = 0; i < kParts; ++i)
    if (g_partBones[i] < 0 || !Bone(g_dp->body, g_partBones[i], pos[i])) return 0;
  for (int i = 0; i < kParts; ++i) {  // Per-part motion per physics step (as for the held part).
    const bool stepped = !g_dp->calmHave[i] || Dist(pos[i], g_dp->calmLast[i]) > 0.001;
    if (g_dp->calmHave[i] && stepped)
      for (int a = 0; a < 3; ++a) g_dp->calmVel[i][a] = 0.6 * ((&pos[i].x)[a] - (&g_dp->calmLast[i].x)[a]) + 0.4 * g_dp->calmVel[i][a];
    if (stepped) g_dp->calmLast[i] = pos[i], g_dp->calmHave[i] = true;
  }
  double total = 0;
  for (int i = 4; i < kParts; ++i) {
    if (i == heldPart || (skipLimb >= 0 && LimbOf(i) == skipLimb)) continue;
    double imp[3];
    for (int a = 0; a < 3; ++a) imp[a] = -Tame(calm) * mass * 0.5 * (g_dp->calmVel[i][a] - g_dp->calmVel[0][a]);  // Limbs: about half a held part.
    const double len = std::sqrt(imp[0] * imp[0] + imp[1] * imp[1] + imp[2] * imp[2]);
    if (len < 1) continue;
    if (len > cap)
      for (double& v : imp) v *= cap / len;
    if (push) Push(g_dp->body, i, imp);
    total += std::min(len, cap);
  }
  return total;
}

// 7j (user: "make it so the limb you grab freezes position entirely"): the grabbed arm or leg keeps the shape it had at
// the grab, held to the hand like a stick: each of its other parts goes to its place at the grab, in the hand's frame
// (turning the controller turns the limb). Pushed for one physics step's full correction, on the limbs' cap; the
// calming leaves these parts alone. The hand's frame in the world: its axes carried through TrackingToWorld.
xrmath::Vec3 AddV(const xrmath::Vec3& a, const xrmath::Vec3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }

bool HandFrame(const xr::HeadPose& grip, xrmath::Vec3 axis[3]) {
  xrmath::Vec3 o, x, y;
  if (!camera::TrackingToWorld(grip.position, o) ||
      !camera::TrackingToWorld(AddV(grip.position, xrmath::Rotate(grip.orientation, {0.1, 0, 0})), x) ||
      !camera::TrackingToWorld(AddV(grip.position, xrmath::Rotate(grip.orientation, {0, 0.1, 0})), y))
    return false;
  axis[0] = xrmath::Normalize(xrmath::Sub(x, o));
  xrmath::Vec3 v = xrmath::Sub(y, o);
  v = xrmath::Sub(v, xrmath::Scale(axis[0], xrmath::Dot(v, axis[0])));
  if (xrmath::Length(v) < 1e-3) return false;
  axis[1] = xrmath::Normalize(v), axis[2] = xrmath::Cross(axis[0], axis[1]);
  return true;
}

int LimbOf(int part) {
  for (int l = 0; l < 4; ++l)
    for (int i = 0; i < 3; ++i)
      if (kLimbs[l][i] == part) return l;
  return -1;
}

// 7k (user: "Limb freeze not working entirely, write custom code so the limbs I grab freeze entirely. No movement at
// all"). 7j's hold guessed each part's mass and capped its pushes at 250, so the limb still moved. Now each part of the
// grabbed limb - the held one too - has its place relative to the HAND at the grab (in the hand's frame), and every
// physics step gets exactly the push that puts it there by the next step: push = mass x (gap - its motion this step).
// The mass is learned per part, from how far each push actually changed the part's motion (Havok's own mass, joints
// and scale all in it), so the pushes stop guessing. body.drag_hold_gain (0.8 of the full step) and
// body.drag_hold_max_impulse.
double HoldGrabbedLimb(int heldPart, const xr::HeadPose& grip, bool push) {
  const int limb = LimbOf(heldPart);
  if (limb < 0) return 0;
  xrmath::Vec3 hand, axis[3];
  if (!camera::TrackingToWorld(grip.position, hand) || !HandFrame(grip, axis)) return 0;
  auto cfg = mod::Cfg();
  const double gain = Tame(cfg->GetFloat("body.drag_hold_gain", 0.8)), cap = cfg->GetFloat("body.drag_hold_max_impulse", 3000.0);
  double total = 0;
  for (int i = 0; i < 3; ++i) {
    const int p = kLimbs[limb][i];
    xrmath::Vec3 pos;
    if (g_partBones[p] < 0 || !Bone(g_dp->body, g_partBones[p], pos)) continue;
    HoldPart& h = g_dp->hold[i];
    if (!g_dp->haveGrabShape) {  // At the grab: its place relative to the hand, in the hand's frame.
      const xrmath::Vec3 r = xrmath::Sub(pos, hand);
      h = {};
      h.local = {xrmath::Dot(r, axis[0]), xrmath::Dot(r, axis[1]), xrmath::Dot(r, axis[2])};
      h.mass = p == heldPart ? 300.0 : 150.0;
      h.last = pos, h.have = true;
      continue;
    }
    // Its motion over the last physics step (the bone moves only when Havok steps).
    if (xrmath::Length(xrmath::Sub(pos, h.last)) > 0.001) {
      const double v[3] = {pos.x - h.last.x, pos.y - h.last.y, pos.z - h.last.z};
      if (h.pushed) {  // What the last push did: the mass that explains it (along the push).
        double num = 0, den = 0;
        for (int a = 0; a < 3; ++a) num += h.imp[a] * h.imp[a], den += h.imp[a] * (v[a] - h.velAtPush[a]);
        if (std::sqrt(num) > 20 && den > 1e-3) h.mass = 0.75 * h.mass + 0.25 * std::clamp(num / den, 20.0, 5000.0);
        h.pushed = false;
      }
      for (int a = 0; a < 3; ++a) h.vel[a] = v[a];
      h.last = pos;
      h.fresh = true;  // A new step: one push for it.
    }
    const xrmath::Vec3& l = h.local;
    const xrmath::Vec3 target = AddV(hand, AddV(xrmath::Scale(axis[0], l.x), AddV(xrmath::Scale(axis[1], l.y), xrmath::Scale(axis[2], l.z))));
    double imp[3];
    for (int a = 0; a < 3; ++a) imp[a] = gain * h.mass * (((&target.x)[a] - (&pos.x)[a]) - h.vel[a]);
    const double len = std::sqrt(imp[0] * imp[0] + imp[1] * imp[1] + imp[2] * imp[2]);
    if (len > cap)
      for (double& v : imp) v *= cap / len;
    if (push && h.fresh) {
      Push(g_dp->body, p, imp);
      for (int a = 0; a < 3; ++a) h.imp[a] = imp[a], h.velAtPush[a] = h.vel[a];
      h.pushed = true, h.fresh = false;
    }
    total += std::min(len, cap);
  }
  if (!g_dp->haveGrabShape) {
    g_dp->haveGrabShape = true;
    LOG_I("bodies", "grabbed limb frozen to the hand: %s, %s, %s", kPartBones[kLimbs[limb][0]], kPartBones[kLimbs[limb][1]], kPartBones[kLimbs[limb][2]]);
  }
  static DWORD lastLog = 0;
  if (GetTickCount() - lastLog > 1000) {
    lastLog = GetTickCount();
    LOG_I("bodies", "frozen limb: learned masses %.0f / %.0f / %.0f", g_dp->hold[0].mass, g_dp->hold[1].mass, g_dp->hold[2].mass);
  }
  return total;
}

double FreezeLimbs(int heldPart, double ticks, double maxSpeed, double mass, double cap, bool push, int skipLimb) {
  xrmath::Vec3 pos[kParts], axis[3];
  for (int i = 0; i < kParts; ++i)
    if (g_partBones[i] < 0 || !Bone(g_dp->body, g_partBones[i], pos[i])) return 0;
  if (!TorsoFrame(pos, axis)) return 0;
  if (!g_dp->haveFrozen) {  // The pose at the grab, in the torso's frame.
    for (int i = 0; i < kParts; ++i) {
      const xrmath::Vec3 r{pos[i].x - pos[0].x, pos[i].y - pos[0].y, pos[i].z - pos[0].z};
      for (int a = 0; a < 3; ++a) (&g_dp->frozen[i].x)[a] = r.x * axis[a].x + r.y * axis[a].y + r.z * axis[a].z;
    }
    g_dp->haveFrozen = true;
    LOG_I("bodies", "frozen limbs: %s's pose held (part %d follows the hand)", ue::ObjName(g_dp->body).c_str(), heldPart);
  }
  // 7i: at most 0.6 of a step's correction - held firmly, not snapped (the joints fight a pose pushed harder).
  const double stiff = 0.6 * Tame(mod::Cfg()->GetFloat("body.drag_freeze_stiffness", 1.0));
  double total = 0;
  for (int i = 4; i < kParts; ++i) {
    const bool stepped = !g_dp->partHave[i] || Dist(pos[i], g_dp->partLast[i]) > 0.001;
    if (g_dp->partHave[i] && stepped)
      for (int a = 0; a < 3; ++a) g_dp->partVel[i][a] = 0.6 * ((&pos[i].x)[a] - (&g_dp->partLast[i].x)[a]) + 0.4 * g_dp->partVel[i][a];
    if (stepped) g_dp->partLast[i] = pos[i], g_dp->partHave[i] = true;
    if (i == heldPart || (skipLimb >= 0 && LimbOf(i) == skipLimb)) continue;
    const xrmath::Vec3& l = g_dp->frozen[i];
    const xrmath::Vec3 target{pos[0].x + axis[0].x * l.x + axis[1].x * l.y + axis[2].x * l.z, pos[0].y + axis[0].y * l.x + axis[1].y * l.y + axis[2].y * l.z,
                              pos[0].z + axis[0].z * l.x + axis[1].z * l.y + axis[2].z * l.z};
    double want[3] = {(target.x - pos[i].x) / ticks, (target.y - pos[i].y) / ticks, (target.z - pos[i].z) / ticks};
    const double wl = std::sqrt(want[0] * want[0] + want[1] * want[1] + want[2] * want[2]);
    if (wl > maxSpeed)
      for (double& w : want) w *= maxSpeed / wl;
    double imp[3];
    for (int a = 0; a < 3; ++a) imp[a] = stiff * mass * (want[a] - g_dp->partVel[i][a]);
    const double len = std::sqrt(imp[0] * imp[0] + imp[1] * imp[1] + imp[2] * imp[2]);
    if (len > cap)
      for (double& v : imp) v *= cap / len;
    if (push && stiff > 0) Push(g_dp->body, i, imp);
    total += std::min(len, cap);
  }
  return total;
}
}  // namespace

void DragTick(uintptr_t controller, const bool grips[2]);

void OnPlayerTick(uintptr_t controller, const bool grips[2]) {
  g_moveLimit = 1.f;
  Resolve();
  if (g_off.physics < 0 || g_off.list < 0) return;
  RememberPawns(controller);  // Even with dragging off: a guard killed before it is switched on is still found.
  if (!debugmenu::DragBodies()) {
    g_drags[0] = {}, g_drags[1] = {};
    return;
  }
  if (!g_off.impulse || g_off.impulseSlot < 0 || !g_off.boneCoords) return;
  for (int k = 0; k < 2; ++k) {
    const bool pressed = grips[k] && !g_gripWas[k];
    g_gripWas[k] = grips[k];
    xrmath::Vec3 hand;
    const xr::HeadPose& gp = xr::Hand(k).grip;
    if (!gp.valid || !camera::TrackingToWorld(gp.position, hand)) continue;
    if (pressed && !g_drags[k].body) {  // 9c: each hand grabs its own body (or the same one by another limb).
      uintptr_t body = 0;
      int32_t bone = -1;
      const bool found = FindBody(controller, hand, body, bone);
      if (!found) LOG_I("bodies", "%s grip: no ragdoll bone within reach (%s)", k == 0 ? "left" : "right", g_lastMiss.c_str());
      if (found) {
        Wake(body);
        g_drags[k] = {body, k, bone, {}, false, {0, 0, 0}, -1, {}, false, {}, false, {0, 0, 0}};
        xr::Pulse(k, 0.5f, 0.06f);
        LOG_I("bodies", "%s hand grabbed %s by %s", k == 0 ? "left" : "right", ue::ObjName(body).c_str(), ue::NameOf(bone).c_str());
      }
    }
  }
  for (int k = 0; k < 2; ++k)
    if (g_drags[k].body) g_dp = &g_drags[k], DragTick(controller, grips);
  g_dp = &g_drags[0];
}

// One hand's drag (g_dp), every tick while it holds a body.
void DragTick(uintptr_t controller, const bool grips[2]) {
  if (!grips[g_dp->hand] || ue::Read<uint8_t>(g_dp->body + g_off.physics) != kPhysHavokRagdoll) {
    LOG_I("bodies", "let go of %s", ue::ObjName(g_dp->body).c_str());
    *g_dp = {};
    return;
  }
  // 5w: one part only (pushing all of them tumbled the whole body). The grabbed bone's part (kPartBones) is pulled.
  // body.drag_havok_index >= 0 forces one part (tuning).
  xrmath::Vec3 hand, at;
  if (!camera::TrackingToWorld(xr::Hand(g_dp->hand).grip.position, hand) || !Bone(g_dp->body, g_dp->bone, at)) return;
  auto cfg = mod::Cfg();
  int part = static_cast<int>(cfg->GetFloat("body.drag_havok_index", -1));
  if (part < 0) part = g_dp->part >= 0 ? g_dp->part : PartFor(g_dp->body, g_dp->bone, at);
  g_dp->part = part;
  if (part < 0 || part >= kParts) {
    LOG_I("bodies", "no ragdoll part found near %s: let go", ue::NameOf(g_dp->bone).c_str());
    *g_dp = {};
    return;
  }
  // 5y: the pushed part's own bone is the one brought to the hand (the grabbed bone may have no part of its own).
  if (g_partBones[part] >= 0 && !Bone(g_dp->body, g_partBones[part], at)) return;
  // 5x: the part follows the hand (user: "like how the Max Payne 2 VR mod does it"): each tick it is given the speed
  // that closes the gap in body.drag_follow_ticks ticks, as an impulse = its mass (body.drag_part_mass) x the speed change.
  // body.drag_gain scales it.
  // Debug menu "Body weight" (1-20, 10 = as tuned): heavier divides the pull.
  const double strength = Tame(cfg->GetFloat("body.drag_gain", 1.0) * 10.0 / std::max(1.0, cfg->GetFloat("body.drag_weight", 10))), ticks = std::max(1.0, cfg->GetFloat("body.drag_follow_ticks", 3.0)),
               cap = cfg->GetFloat("body.drag_max_impulse", 400.0), slack = cfg->GetFloat("body.drag_slack_cm", 2.0),
               maxSpeed = cfg->GetFloat("body.drag_max_speed_cm", 8.0), leash = cfg->GetFloat("body.drag_leash_cm", 80.0);
  // 5z (spasms with the hand still): Havok steps less often than the player tick and takes queued pushes only when it
  // steps. Pushing every tick stacked 2-3 pushes per step, and the per-tick motion read 0 then a jump, so the
  // correction overshot and swung back. Now the motion is measured per physics step (when the bone actually moved),
  // and a new push goes in only once the last one has been taken (the mesh instance's queue at +0x238 is empty).
  const uintptr_t inst = g_off.meshInstance >= 0 ? ue::Read<uintptr_t>(g_dp->body + g_off.meshInstance) : 0;
  const bool pending = inst && ue::Read<int32_t>(inst + 0x23C) > 0;
  const bool stepped = !g_dp->havePos || Dist(at, g_dp->lastPos) > 0.001;
  if (g_dp->havePos && stepped)
    for (int a = 0; a < 3; ++a) g_dp->vel[a] = 0.6 * ((&at.x)[a] - (&g_dp->lastPos.x)[a]) + 0.4 * g_dp->vel[a];
  if (stepped) g_dp->lastPos = at, g_dp->havePos = true;
  // The hand, smoothed a little: tracking jitter shouldn't shake a body.
  if (!g_dp->haveHand) g_dp->hand3 = hand, g_dp->haveHand = true;
  for (int a = 0; a < 3; ++a) (&g_dp->hand3.x)[a] += 0.35 * ((&hand.x)[a] - (&g_dp->hand3.x)[a]);
  hand = g_dp->hand3;
  const double gap = Dist(at, hand), pull = gap > slack ? (gap - slack) / gap : 0.0;  // A little slack: no buzz at rest.
  if (gap > leash) {  // 5y: snagged or pulling the wrong part: let go rather than yank ever harder.
    LOG_I("bodies", "%s slipped from the hand (%.0f cm)", ue::ObjName(g_dp->body).c_str(), gap);
    xr::Pulse(g_dp->hand, 0.3f, 0.05f);
    *g_dp = {};
    return;
  }
  const double mass = cfg->GetFloat("body.drag_part_mass", 300.0);  // 5w-5z nudges measured 100-900, feet ~270.
  // The speed wanted: close the gap in `ticks` steps, no faster than maxSpeed (cm per step).
  double want[3];
  for (int a = 0; a < 3; ++a) want[a] = ((&hand.x)[a] - (&at.x)[a]) * pull / ticks;
  const double wantLen = std::sqrt(want[0] * want[0] + want[1] * want[1] + want[2] * want[2]);
  if (wantLen > maxSpeed) want[0] *= maxSpeed / wantLen, want[1] *= maxSpeed / wantLen, want[2] *= maxSpeed / wantLen;
  double imp[3];
  for (int a = 0; a < 3; ++a) imp[a] = strength * mass * (want[a] - g_dp->vel[a]);
  double len = std::sqrt(imp[0] * imp[0] + imp[1] * imp[1] + imp[2] * imp[2]);
  if (len > cap) imp[0] *= cap / len, imp[1] *= cap / len, imp[2] *= cap / len;
  // Inside the slack the body is left to itself (no braking against its own slump, which also twitched it).
  if (pull <= 0) len = 0;
  // 7k: a frozen limb's held part is put on the hand by the hold itself (exactly, every step).
  const bool holding = debugmenu::HoldGrabbedLimb() && LimbOf(part) >= 0;
  if (!pending && pull > 0 && !holding) Push(g_dp->body, part, imp);
  // 6b: the bulk of him follows too. Hauling the whole body through one light part took pushes big enough to make
  // that part overshoot and spasm (the 6a cap raise made it worse) while the body still dragged. So the torso (parts
  // 0-3) gets its own push toward the same wanted speed, from the pelvis's motion per step, and the held part only
  // has to lead. body.drag_body_gain / body.drag_body_max_impulse (per torso part).
  // 7l (user: "just make the body lighter so a player can freely move them easier"): the log had the held part asking
  // 300-1300 against a cap of 100 and the torso 400-1500 against 300, the body trailing 20-57 cm behind the hand. The
  // held part's cap stays as tuned (it kept the limbs still); the bulk is lightened instead: each physics step every
  // torso part is lifted by body.drag_lightness x body.drag_lift (part of his weight carried), and the torso's follow
  // is stronger (above).
  const double lightness = std::clamp(cfg->GetFloat("body.drag_lightness", 0.5), 0.0, 1.0);
  if (!pending && lightness > 0) {
    const double lift[3] = {0, 0, lightness * cfg->GetFloat("body.drag_lift", 150.0)};
    for (int t = 0; t < 4; ++t) Push(g_dp->body, t, lift);
  }
  xrmath::Vec3 pelvis;
  double bodyLen = 0;
  if (part > 3 && g_partBones[0] >= 0 && Bone(g_dp->body, g_partBones[0], pelvis)) {
    const bool pStepped = !g_dp->havePelvis || Dist(pelvis, g_dp->lastPelvis) > 0.001;
    if (g_dp->havePelvis && pStepped)
      for (int a = 0; a < 3; ++a) g_dp->pelvisVel[a] = 0.6 * ((&pelvis.x)[a] - (&g_dp->lastPelvis.x)[a]) + 0.4 * g_dp->pelvisVel[a];
    if (pStepped) g_dp->lastPelvis = pelvis, g_dp->havePelvis = true;
    // 7l: "Body lightness" lets the torso follow harder (its cap x1..x4) and lift as hard as it slides.
    const double bodyGain = Tame(cfg->GetFloat("body.drag_body_gain", 0.3)),
                 bodyCap = cfg->GetFloat("body.drag_body_max_impulse", 300.0) * (1.0 + 3.0 * lightness);
    double bimp[3];
    for (int a = 0; a < 3; ++a) bimp[a] = bodyGain * mass * (want[a] - g_dp->pelvisVel[a]);
    if (bimp[2] > 0) bimp[2] *= 0.5 + 0.5 * lightness;  // He's lifted mostly by the held part: the torso mostly slides.
    bodyLen = std::sqrt(bimp[0] * bimp[0] + bimp[1] * bimp[1] + bimp[2] * bimp[2]);
    if (bodyLen > bodyCap) bimp[0] *= bodyCap / bodyLen, bimp[1] *= bodyCap / bodyLen, bimp[2] *= bodyCap / bodyLen;
    if (!pending && pull > 0)
      for (int t = 0; t < 4; ++t) Push(g_dp->body, t, bimp);
  }
  // 7g: frozen limbs take over from the stiff limb (the whole pose is held, the held limb with it).
  // 7i: the limbs' own pushes have their own cap (body.drag_limb_max_impulse), not the held part's "Max tug".
  const double limbCap = std::min(cap, cfg->GetFloat("body.drag_limb_max_impulse", 250.0));
  const bool frozen = debugmenu::FreezeLimbs();
  // 7j: the grabbed limb held in its shape (it takes over from the stiff limb, and the frozen and calm pushes leave it).
  const int heldLimb = debugmenu::HoldGrabbedLimb() ? LimbOf(part) : -1;
  const double calmImp = CalmLimbs(part, mass, !pending, heldLimb);  // 7i: the swing taken out (relative to the pelvis).
  const double limbImp = frozen ? FreezeLimbs(part, ticks, maxSpeed, mass, limbCap, !pending, heldLimb)
                         : debugmenu::StiffLimbs() && heldLimb < 0 ? StiffenLimb(part, hand, ticks, maxSpeed, mass, limbCap, !pending) : 0;
  const double holdImp = heldLimb >= 0 ? HoldGrabbedLimb(part, xr::Hand(g_dp->hand).grip, !pending) : 0;
  static DWORD lastLog = 0;
  if (GetTickCount() - lastLog > 1000) {
    lastLog = GetTickCount();
    LOG_I("bodies", "dragging %s: bone %.0f cm from the hand, impulse %.0f on part %d, torso %.0f x4, %s %.0f, calm %.0f, held limb %.0f",
          ue::ObjName(g_dp->body).c_str(), gap, len, part, bodyLen, frozen ? "frozen limbs" : "stiff limb", limbImp, calmImp, holdImp);
  }
  // Slowed as if carrying: the stick's push is capped at the carry speed over the run speed (130 / 400).
  if (g_off.speedCarry >= 0 && g_off.speedRun >= 0) {
    const float carry = ue::Read<float>(controller + g_off.speedCarry), run = ue::Read<float>(controller + g_off.speedRun);
    if (carry > 0 && run > carry) g_moveLimit = carry / run;
  }
}

float MoveLimit() { return g_moveLimit; }
bool Dragging(int hand) { return hand >= 0 && hand < 2 && g_drags[hand].body != 0; }

// 7c ("bodies still aren't moving"): the log had the pistol holster taking every grip reached down to a body (the
// holster follows the head, so crouched over a guard it's down by him). A body in reach wins over the holsters.
bool BodyInReach(uintptr_t controller, int hand) {
  Resolve();
  if (!debugmenu::DragBodies() || g_off.physics < 0 || g_off.list < 0 || !g_off.boneCoords || hand < 0 || hand > 1 || g_drags[hand].body) return false;
  xrmath::Vec3 at;
  const xr::HeadPose& gp = xr::Hand(hand).grip;
  if (!gp.valid || !camera::TrackingToWorld(gp.position, at)) return false;
  RememberPawns(controller);
  uintptr_t body = 0;
  int32_t bone = -1;
  if (!FindBody(controller, at, body, bone)) return false;
  LOG_I("bodies", "%s grip: %s in reach, so it takes the grip (not a holster)", hand == 0 ? "left" : "right", ue::ObjName(body).c_str());
  return true;
}

bool BlockPickup(uintptr_t controller) {
  if (!debugmenu::DragBodies()) return false;
  Resolve();
  if (g_off.iManager < 0 || g_off.interactions < 0 || g_off.owner < 0 || g_off.physics < 0) return false;
  const uintptr_t mgr = ue::Read<uintptr_t>(controller + g_off.iManager);
  const uintptr_t data = mgr ? ue::Read<uintptr_t>(mgr + g_off.interactions) : 0;
  const int32_t num = mgr ? ue::Read<int32_t>(mgr + g_off.interactions + 4) : 0;
  if (!data || num <= 0 || num > 64) return false;
  const int32_t sel = g_off.selected >= 0 ? ue::Read<int32_t>(mgr + g_off.selected) : -1;
  const uintptr_t it = ue::Read<uintptr_t>(data + (sel >= 0 && sel < num ? sel : 0) * 4);
  return IsBodyPickup(it);
}

bool IsBodyPickup(uintptr_t it) {
  if (!it || !debugmenu::DragBodies()) return false;
  Resolve();
  if (g_off.owner < 0 || g_off.physics < 0 || ue::ObjName(ue::ObjClass(it)) != "ENpcZoneInteraction") return false;
  uintptr_t who = ue::Read<uintptr_t>(it + g_off.owner);
  if (who && ue::ObjName(ue::ObjClass(who)).find("Controller") != std::string::npos) who = ue::Read<uintptr_t>(who + g_off.pawn);
  static uintptr_t logged = 0;
  if (it != logged) logged = it, LOG_I("bodies", "%s owner: %s (%s), physics %u", ue::ObjName(it).c_str(), who ? ue::ObjName(who).c_str() : "none",
                                     who ? ue::ObjName(ue::ObjClass(who)).c_str() : "-", who ? ue::Read<uint8_t>(who + g_off.physics) : 0);
  return who && IsBody(who);  // A body (knocked out / dead, settled or not: 6y), not a guard.
}

}  // namespace scctvr::bodies
