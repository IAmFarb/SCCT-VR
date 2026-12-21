#include "body/sam_hands.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <iterator>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "body/hand_palette.h"
#include "comfort/comfort.h"
#include "core/mod.h"
#include "core/ue_reflect.h"
#include "core/xr_math.h"
#include "diagnostics/log.h"
#include "input/xr_session.h"
#include "weapons/weapons.h"
#include "interact/grab_takedown.h"
#include "interact/throwing.h"
#include "body/glove_swap.h"

namespace scctvr::camera {
bool CallFunction(uintptr_t object, uintptr_t function, void* parms);
bool TrackingToWorld(const xrmath::Vec3& xrPos, xrmath::Vec3& world);
bool WorldToTracking(const xrmath::Vec3& world, xrmath::Vec3& xrPos);
bool CurrentMapping(double base[3], int32_t& yaw);
bool OpticView();  // 9d: the optic cable is the headset view.
}
namespace scctvr::render {
unsigned DeviceGeneration();  // 8g: device_hooks - one per mission.
int SamBaselineFrames();       // 8h: gameplay frames seen without Sam (to tell his draws apart).
int SamDrawsFound();           // 8h: his draws found when shown (-1: not yet).
void ForgetSam();              // 8h: look for his draws afresh.
void SetSamIdPhase(int phase);  // 8j: 0 off, 1 note draws at his normal scale, 2 at half.
int SamIdentify();             // 8j: his draws = those that shrank; how many (0: none).
bool HaveSamPrints();          // 8l: prints of his draws saved from an earlier level.
void SetSamPrintMode(bool on); // 8l: shown without a baseline - his draws known by their prints.
bool SamFoundByPrint();        // 8l.
}

namespace scctvr::debugmenu {
void SetUserSetting(const std::string& key, const std::string& value);
}

namespace scctvr::body {
namespace {

// 8m/8n (user: "when holding a gun I can hold down X to adjust the offset"): each hand's offset on its controller, in the
// grip's frame - body.hand_offset_[<pistol|rifle>_]<l|r>_x/y/z (cm) and _qx.._qw. With a gun in hand it moves that
// hand's whole controller pose (xr::SetHandOffset: Sam's hand, the gun and its aim as one); with nothing in hand, his
// hand only (and set only with body.hand_adjust_empty). Hold X: they stay where they are; move your hand, tap X: saved.
const char* const kOffsetWhat[] = {"", "pistol", "rifle"};
int OffsetWhat(int k) {  // 0 nothing in hand, 1 the pistol, 2 the SC-20K (its trigger hand), -1 something else.
  const weapons::HandJob j = weapons::JobOf(k);
  if (j == weapons::kJobPistol) return 1;
  if (j == weapons::kJobRifle) return 2;
  return j == weapons::kJobNone && !throwing::Holding(k) ? 0 : -1;
}
const char* const kOffsetParts[] = {"x", "y", "z", "qx", "qy", "qz", "qw"};
const std::string& OffsetKey(int what, int k, int part) {
  static std::string keys[3][2][7];
  std::string& s = keys[what][k][part];
  if (s.empty()) s = std::string("body.hand_offset_") + kOffsetWhat[what] + (what ? "_" : "") + (k ? "r_" : "l_") + kOffsetParts[part];
  return s;
}
struct HandOffset {
  xrmath::Quat q{0, 0, 0, 1};
  xrmath::Vec3 t{0, 0, 0};  // Metres.
};
HandOffset OffsetOf(int what, int k) {
  const auto cfg = mod::Cfg();
  double v[7];
  for (int i = 0; i < 7; ++i) v[i] = cfg->GetFloat(OffsetKey(what, k, i), i == 6 ? 1 : 0);
  HandOffset o;
  o.t = {v[0] / 100, v[1] / 100, v[2] / 100};
  const double n = std::sqrt(v[3] * v[3] + v[4] * v[4] + v[5] * v[5] + v[6] * v[6]);
  o.q = n > 1e-6 ? xrmath::Quat{v[3] / n, v[4] / n, v[5] / n, v[6] / n} : xrmath::Quat{0, 0, 0, 1};
  return o;
}
xr::HeadPose Offset(const xr::HeadPose& gp, const HandOffset& o) {
  xr::HeadPose r = gp;
  const xrmath::Vec3 d = xrmath::Rotate(gp.orientation, o.t);
  r.position.x += d.x, r.position.y += d.y, r.position.z += d.z;
  r.orientation = xrmath::Mul(gp.orientation, o.q);
  return r;
}
HandOffset Between(const xr::HeadPose& from, const xr::HeadPose& to) {  // The offset taking `from` onto `to`.
  const xrmath::Quat fi = xrmath::Conjugate(from.orientation);
  return {xrmath::Mul(fi, to.orientation), xrmath::Rotate(fi, xrmath::Sub(to.position, from.position))};
}
void SaveOffset(int what, int k, const HandOffset& o) {
  const double v[7] = {o.t.x * 100, o.t.y * 100, o.t.z * 100, o.q.x, o.q.y, o.q.z, o.q.w};
  for (int i = 0; i < 7; ++i) {
    char buf[32];
    snprintf(buf, sizeof buf, "%.4f", v[i]);
    debugmenu::SetUserSetting(OffsetKey(what, k, i), buf);
  }
}
struct {
  bool on = false;
  int what[2] = {-1, -1};  // What each hand held when it started (-1: not adjusted).
  xr::HeadPose frozen[2];  // Each adjusted hand as shown when it started (tracking space, its offset in).
} g_handAdjust;
uintptr_t g_keptPawn = 0;  // 8m: the Sam whose hand probes were kept over an alt-tab (handpal::Keep).

// Recon (PLAYTEST-5l, memprobe on the running game): ProcessEvent does run natives (their Script is EX_NativeParm
// stubs: 0x29 + the parameter's property, so parms are read from our buffer). Sam's skeleton is a Biped: "B Head",
// "B Neck", "B Spine".."B Spine2", "B L/R Clavicle", "B L/R UpperArm", "B L/R Forearm", "B L/R Hand", fingers,
// "B L/R Thigh"/"Calf"/"Foot". Functions: Actor.SetBoneScale(int Slot, float BoneScale, name BoneName),
// Pawn.SetBoneChainTarget(int in_chain, vector in_worldposdelta, vector in_worldpos, vector in_normal),
// Actor.GetBoneCoords(name BoneName, bool ForceRefresh) -> Coords (Origin, X, Y, Z).
struct Fns {
  bool tried = false;
  uintptr_t setBoneScale = 0, chainTarget = 0, boneCoords = 0;
  int32_t head = -1, lThigh = -1, rThigh = -1, lHand = -1, rHand = -1;
  int offPawn = -1;
} g_fn;
uintptr_t g_scaledPawn = 0;
bool g_showing = false;
bool g_redetect = false;  // 8j: the hand probes found nothing - his draws looked for afresh.
std::atomic<bool> g_remeasure{false};  // 9c: RemeasureHands asked (from the VR menu).
xrmath::Vec3 g_bones[2];  // Sam's hand bones at the last tick his body was shown.
bool g_haveBones = false;
float g_curlNow[2][4] = {};  // 7z: the curls last sent (thumb, index, middle, ring), for the recorded finger poses.
uintptr_t g_controllerNow = 0;

// 8h (user: "Add an option for lock on hand poses"): while a hand grips a ledge, a pipe or a ladder, or Sam holds a guard,
// that hand is drawn where his own grab animation puts it (on the ledge, round the guard - the game's gripping fingers)
// instead of at the controller, moved by that grab's saved offset in his hand's own frame (body.lock_<grab>_<l|r>_*:
// x along the fingers, y toward the thumb, z across the back of the hand, cm; qx..qw a turn), set in the 3D editor.
// Switches: body.lock_on_poses (all), body.lock_ledge / lock_pipe / lock_ladder / lock_guard.
const char* LockGrab(int hand, float grip) {
  auto cfg = mod::Cfg();
  if (!cfg->GetBool("body.lock_on_poses", true) || !g_controllerNow) return nullptr;
  const std::string& st = comfort::LiveState(g_controllerNow);
  const bool held = grip > 0.5f;
  if ((st == "s_Ledge" || st == "s_GrabbingLedge") && held && cfg->GetBool("body.lock_ledge", true)) return "ledge";
  if ((st == "s_HandOverHand" || st == "s_HandOverHandFeetUp" || st == "s_GrabbingHandOverHand" || st == "s_Pipe") && held &&
      cfg->GetBool("body.lock_pipe", true))
    return "pipe";
  if ((st == "s_NarrowLadder" || st == "s_GrabbingNarrowLadder") && held && cfg->GetBool("body.lock_ladder", true)) return "ladder";
  // Holding a guard his left arm holds him; the right hand stays free for the punch and the knife.
  if ((st == "s_Grab" || st == "s_GrabTargeting") && hand == 0 && cfg->GetBool("body.lock_guard", true)) return "guard";
  // 9b (user: "If a model can be held by sam I want it to appear in the model grabber. No exceptions"): a body carried over
  // his shoulder - both hands where his carry animation has them, like holding a guard.
  if (st == "s_Carry" && cfg->GetBool("body.lock_carry", true)) return "carry";
  return nullptr;
}
struct LockNow {
  const char* grab = nullptr;
  handpal::Affine bone;  // His hand's frame (world, columns: to the fingers, to the thumb, across) as animated.
  handpal::Affine offset;
} g_lockNow[2];
struct Anchor {  // 8h: a hand held where it took hold (lock_mode anchor): its grip frame as world points.
  bool on = false;
  const char* grab = nullptr;
  xrmath::Vec3 world[4];  // The grip point, and 10 cm along its x, y and z.
  bool haveWorld = false;  // world[] holds a grab (kept after letting go, for the glide back).
  double blend = 0;        // 0 at the controller .. 1 on the anchor.
  xr::HeadPose shown;      // The pose the hand was last shown at (tracking).
  bool shownValid = false;
} g_anchor[2];

int32_t NameIndex(const char* name) {
  for (int i = 0, n = ue::NameCount(); i < n; ++i)
    if (ue::NameOf(i) == name) return i;
  return -1;
}

void Resolve() {
  if (g_fn.tried) return;
  g_fn.tried = true;
  g_fn.setBoneScale = ue::FindObject("SetBoneScale", "Function", "Actor");
  g_fn.chainTarget = ue::FindObject("SetBoneChainTarget", "Function", "Pawn");
  g_fn.boneCoords = ue::FindObject("GetBoneCoords", "Function", "Actor");
  g_fn.head = NameIndex("B Head"), g_fn.lThigh = NameIndex("B L Thigh"), g_fn.rThigh = NameIndex("B R Thigh");
  g_fn.lHand = NameIndex("B L Hand"), g_fn.rHand = NameIndex("B R Hand");
  g_fn.offPawn = ue::OffsetOf("Controller", "Pawn");
  LOG_I("body", "Sam's hands: SetBoneScale %s, SetBoneChainTarget %s, GetBoneCoords %s; bones head %d hands %d/%d",
        g_fn.setBoneScale ? "ok" : "MISSING", g_fn.chainTarget ? "ok" : "MISSING", g_fn.boneCoords ? "ok" : "MISSING", g_fn.head,
        g_fn.lHand, g_fn.rHand);
}

void Scale(uintptr_t pawn, int slot, int32_t bone, float scale) {
  struct {
    int32_t slot;
    float scale;
    int32_t bone;  // FName: 4 bytes in this engine (SetBoneScale's parms are 0x0C)
  } parms{slot, scale, bone};
  camera::CallFunction(pawn, g_fn.setBoneScale, &parms);
}

bool BoneOrigin(uintptr_t pawn, int32_t bone, xrmath::Vec3& out) {
  struct {  // GetBoneCoords: name +0x00, bool +0x04, Coords (Origin, X, Y, Z) +0x08.
    int32_t bone;
    uint32_t forceRefresh;
    float coords[12];
  } p{bone, 1, {}};
  if (!camera::CallFunction(pawn, g_fn.boneCoords, &p)) return false;
  out = {p.coords[0], p.coords[1], p.coords[2]};
  return true;
}

// --- 6h: Sam's real hands at the controllers through his GPU bone palette (body/hand_palette). Game thread side:
// his gear hidden (actors based on him: goggles, pouches, the guns on his back; a gun or the knife taken off him
// shows), the probes (one bone at a time at half scale), his mesh -> world transform from the probe pivots, and
// every tick each hand's change and the collapse points, in mesh space.
xrmath::Vec3 AddV(const xrmath::Vec3& a, const xrmath::Vec3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }

const char* const kProbeBones[handpal::kProbeCount] = {"B L Hand", "B R Hand", "B L Clavicle", "B R Clavicle", "B Head", "B L Foot", "B R Foot", "B L Forearm", "B R Forearm", "B L UpperArm", "B R UpperArm", "B L Finger0", "B L Finger1", "B L Finger2", "B L Finger3", "B R Finger0", "B R Finger1", "B R Finger2", "B R Finger3",
                                                           "B L Finger01", "B L Finger11", "B L Finger21", "B L Finger31", "B R Finger01", "B R Finger11", "B R Finger21", "B R Finger31"};
// 6i: a probe's fixed point is its bone's PARENT joint (SetBoneScale works in the parent's space): matched with these.
const char* const kFitBones[handpal::kProbeCount] = {"B L Forearm", "B R Forearm", "B Neck", "B Neck", "B Neck", "B L Calf", "B R Calf", "B L UpperArm", "B R UpperArm", "B L Clavicle", "B R Clavicle", "B L Hand", "B L Hand", "B L Hand", "B L Hand", "B R Hand", "B R Hand", "B R Hand", "B R Hand",
                                                         "B L Finger0", "B L Finger1", "B L Finger2", "B L Finger3", "B R Finger0", "B R Finger1", "B R Finger2", "B R Finger3"};

struct Hands {
  uintptr_t pawn = 0;
  int phase = 0, probe = 0, ticks = 0;
  int32_t bones[handpal::kProbeCount] = {}, fit[handpal::kProbeCount] = {};
  xrmath::Vec3 world[handpal::kProbeCount], own[handpal::kProbeCount];  // Parent joints, and the probed bones themselves.
  std::vector<uintptr_t> gear;
  DWORD gearScan = 0;
  int hiddenWord = -2;
  uint32_t hiddenMask = 0;
} g_hands;

bool IsActorObj(uintptr_t o) {
  uintptr_t c = ue::ObjClass(o);
  for (int i = 0; c && i < 32; ++i, c = ue::Read<uintptr_t>(c + 0x28))
    if (ue::ObjName(c) == "Actor") return true;
  return false;
}

void SetHiddenBit(uintptr_t a, bool hide) {
  if (g_hands.hiddenWord < 0 || !g_hands.hiddenMask) return;
  uint32_t* w = reinterpret_cast<uint32_t*>(a + g_hands.hiddenWord);
  const uint32_t want = hide ? (*w | g_hands.hiddenMask) : (*w & ~g_hands.hiddenMask);
  if (want != *w) *w = want;
}

void ShowGear() {
  for (uintptr_t a : g_hands.gear)
    if (ue::IsLive(a)) SetHiddenBit(a, false);
  g_hands.gear.clear();
}

// 9b: which outfit Sam wears - his mesh's name (each outfit is its own mesh) - so his hands' saved measurements are only
// ever used for, and saved over, the same outfit's (user: level 3's hands "bent or misplaced": the bank had taken another
// outfit's set, matched only by where his pieces sit in the game's buffers).
std::string Outfit(uintptr_t pawn) {
  static const int offMesh = ue::OffsetOf("Actor", "Mesh");
  const uintptr_t mesh = pawn && offMesh >= 0 ? ue::Read<uintptr_t>(pawn + offMesh) : 0;
  return mesh ? ue::ObjName(mesh) : std::string();
}
// 9c: his outfit and the level (its package): what his hands' saved measurements are kept under.
std::string MeasureKey(uintptr_t pawn) {
  const std::string path = pawn ? ue::ObjPath(pawn) : std::string();
  return Outfit(pawn) + "@" + path.substr(0, path.find('.'));
}

// 9b (user, pictures of four levels: "each of the hands looks different. I want one universal hand model forced upon each
// level"): drawing level 1's saved gloves through another outfit's shader came out black or blocky. So Sam himself wears
// level 1's outfit everywhere: on the Lighthouse his mesh and skins are noted (SCCTVR\forced_outfit.txt); on any other
// level, as soon as he's there, that mesh is found (or loaded: Object.DynamicLoadObject) and put on him (Actor.LinkMesh,
// keeping his animation), with its skins. The game then draws level 1's hands itself, lit as any model, and his hands'
// measurements are the same outfit's everywhere. body.force_outfit off: each level's own (the glove swap still applies).
namespace {
struct OutfitRec {
  std::string mesh, meshClass;
  std::vector<std::pair<std::string, std::string>> skins;  // Path, class ("" for none).
};
std::wstring OutfitFile() { return mod::DataDir() + L"\\forced_outfit.txt"; }
bool ReadOutfit(OutfitRec& r) {
  FILE* f = nullptr;
  if (_wfopen_s(&f, OutfitFile().c_str(), L"rb") || !f) return false;
  char line[512];
  while (fgets(line, sizeof line, f)) {
    char kind[16] = {}, path[400] = {}, cls[64] = {};
    if (sscanf_s(line, "%15s %399s %63s", kind, unsigned(sizeof kind), path, unsigned(sizeof path), cls, unsigned(sizeof cls)) < 2) continue;
    const std::string p = std::strcmp(path, "-") == 0 ? "" : path;
    if (std::strcmp(kind, "mesh") == 0) r.mesh = p, r.meshClass = cls;
    else if (std::strcmp(kind, "skin") == 0) r.skins.push_back({p, cls});
  }
  fclose(f);
  return !r.mesh.empty();
}
void WriteOutfit(const OutfitRec& r) {
  FILE* f = nullptr;
  if (_wfopen_s(&f, OutfitFile().c_str(), L"wb") || !f) return;
  fprintf(f, "mesh %s %s\n", r.mesh.c_str(), r.meshClass.c_str());
  for (const auto& [p, c] : r.skins) fprintf(f, "skin %s %s\n", p.empty() ? "-" : p.c_str(), c.empty() ? "-" : c.c_str());
  fclose(f);
}
int ParamOffsetIn(uintptr_t fn, const char* name) {
  for (int i = 0, n = fn ? ue::ObjectCount() : 0; i < n; ++i) {
    const uintptr_t o = ue::ObjectAt(i);
    if (o && ue::ObjOuter(o) == fn && ue::ObjName(o) == name) return ue::PropertyOffset(o);
  }
  return -1;
}
struct OutfitFns {
  bool tried = false;
  int mesh = -1, skins = -1;
  uintptr_t link = 0, load = 0;
  const char* linkName = "LinkMesh";
  int linkMesh = -1, linkKeep = -1, loadName = -1, loadClass = -1, loadMayFail = -1;
  uintptr_t switchMesh = 0;  // 9b: EPlayerController.SwitchMesh, when it takes a mesh (used without LinkMesh).
  int switchParam = -1;
  uintptr_t switchToAlternate = 0;  // 9b: SwitchMesh with no parameters (the level's alternate outfit).
  uintptr_t switchLevel = 0;        // 9c: SwitchMesh(ELevel) - this game's: the level's alternate outfit, the level given.
  int switchLevelParam = -1;
  int level = -1, samMesh = -1, samMeshAlt = -1;
} g_of;
void ResolveOutfit() {
  if (g_of.tried) return;
  g_of.tried = true;
  g_of.mesh = ue::OffsetOf("Actor", "Mesh"), g_of.skins = ue::OffsetOf("Actor", "Skins");
  g_of.link = ue::FindObject("LinkMesh", "Function", "Actor");
  // 9c (the log: "LinkMesh MISSING" but "Actor.SetMesh (NewMesh, bKeepAnim)"): this game's name for it.
  if (!g_of.link) g_of.link = ue::FindObject("SetMesh", "Function", "Actor"), g_of.linkName = "SetMesh";
  g_of.load = ue::FindObject("DynamicLoadObject", "Function", "Object");
  g_of.linkMesh = ParamOffsetIn(g_of.link, "NewMesh"), g_of.linkKeep = ParamOffsetIn(g_of.link, "bKeepAnim");
  g_of.loadName = ParamOffsetIn(g_of.load, "ObjectName"), g_of.loadClass = ParamOffsetIn(g_of.load, "ObjectClass");
  g_of.loadMayFail = ParamOffsetIn(g_of.load, "MayFail");
  LOG_I("body", "outfit: Mesh +%d, Skins +%d, Actor.%s %s (NewMesh +%d, bKeepAnim +%d), DynamicLoadObject %s (+%d, +%d, +%d)", g_of.mesh, g_of.skins,
        g_of.linkName, g_of.link ? "ok" : "MISSING", g_of.linkMesh, g_of.linkKeep, g_of.load ? "ok" : "MISSING", g_of.loadName, g_of.loadClass,
        g_of.loadMayFail);
  // 9b: every function named ...Mesh... / ...Skin... on Sam's and his controller's classes, with its parameters, logged once,
  // and EPlayerController.SwitchMesh noted by what it takes.
  static const char* const kOwners[] = {"Object", "Actor", "Pawn", "EPawn", "ESam", "Controller", "PlayerController", "EPlayerController"};
  for (int i = 0, n = ue::ObjectCount(); i < n; ++i) {
    const uintptr_t fn = ue::ObjectAt(i);
    if (!fn || ue::ObjName(ue::ObjClass(fn)) != "Function") continue;
    std::string name = ue::ObjName(fn), lower = name;
    for (char& c : lower) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    if (lower.find("mesh") == std::string::npos && lower.find("skin") == std::string::npos) continue;
    const std::string owner = ue::ObjName(ue::ObjOuter(fn));
    if (std::find_if(std::begin(kOwners), std::end(kOwners), [&](const char* o) { return owner == o; }) == std::end(kOwners)) continue;
    std::string params;
    uintptr_t meshParam = 0, levelParam = 0;
    int count = 0;
    for (int j = 0; j < n; ++j) {
      const uintptr_t p = ue::ObjectAt(j);
      if (!p || ue::ObjOuter(p) != fn) continue;
      ++count;
      const std::string pc = ue::ObjName(ue::ObjClass(p));
      params += (params.empty() ? "" : ", ") + ue::ObjName(p) + ":" + pc;
      std::string pn = ue::ObjName(p);
      for (char& c : pn) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
      if (pc == "ObjectProperty" && pn.find("mesh") != std::string::npos && !meshParam) meshParam = p;    // (Only a mesh's.)
      if (pc == "ObjectProperty" && pn.find("level") != std::string::npos && !levelParam) levelParam = p;  // 9c.
    }
    LOG_I("body", "outfit: function %s.%s (%s)", owner.c_str(), name.c_str(), params.empty() ? "no parameters" : params.c_str());
    if (name == "SwitchMesh" && owner == "EPlayerController") {
      if (meshParam) g_of.switchMesh = fn, g_of.switchParam = ue::PropertyOffset(meshParam);
      else if (levelParam && count == 1) g_of.switchLevel = fn, g_of.switchLevelParam = ue::PropertyOffset(levelParam);
      else if (params.empty()) g_of.switchToAlternate = fn;
    }
  }
  // 9b: each level names Sam's outfit and an alternate (EchelonLevelInfo.SamMesh / SamMeshAlternate); SwitchMesh is the
  // game's own swap to the alternate.
  g_of.level = ue::OffsetOf("Actor", "Level");
  g_of.samMesh = ue::OffsetOf("EchelonLevelInfo", "SamMesh"), g_of.samMeshAlt = ue::OffsetOf("EchelonLevelInfo", "SamMeshAlternate");
  LOG_I("body", "outfit: Level +%d, EchelonLevelInfo.SamMesh +%d, SamMeshAlternate +%d, SwitchMesh %s", g_of.level, g_of.samMesh, g_of.samMeshAlt,
        g_of.switchMesh        ? "takes a mesh"
        : g_of.switchLevel     ? "takes the level (its alternate)"
        : g_of.switchToAlternate ? "takes nothing (the alternate)"
                               : "MISSING");
}
// The object at `path` (Package.Name) of class `cls`: already in memory, else loaded by the game.
uintptr_t FindOrLoad(uintptr_t caller, const std::string& path, const std::string& cls) {
  if (path.empty()) return 0;
  const std::string name = path.substr(path.find_last_of('.') + 1);
  for (int i = 0, n = ue::ObjectCount(); i < n; ++i) {
    const uintptr_t o = ue::ObjectAt(i);
    if (o && ue::ObjName(o) == name && ue::ObjName(ue::ObjClass(o)) == cls && ue::ObjPath(o) == path) return o;
  }
  const uintptr_t clsObj = ue::FindObject(cls, "Class");
  if (!g_of.load || g_of.loadName < 0 || g_of.loadClass < 0 || !clsObj) return 0;
  struct FString {
    const wchar_t* data;
    int32_t num, max;
  };
  const std::wstring w(path.begin(), path.end());
  const uint16_t parmsSize = ue::Read<uint16_t>(g_of.load + 0x74), retOff = ue::Read<uint16_t>(g_of.load + 0x76);
  std::vector<uint8_t> parms(std::max<uint16_t>(parmsSize, 64), 0);
  const FString s{w.c_str(), static_cast<int32_t>(w.size() + 1), static_cast<int32_t>(w.size() + 1)};
  memcpy(parms.data() + g_of.loadName, &s, sizeof s);
  memcpy(parms.data() + g_of.loadClass, &clsObj, sizeof clsObj);
  if (g_of.loadMayFail >= 0) parms[g_of.loadMayFail] = 1;
  camera::CallFunction(caller, g_of.load, parms.data());
  uintptr_t got = 0;
  if (retOff + sizeof got <= parms.size()) memcpy(&got, parms.data() + retOff, sizeof got);
  return got && ue::IsLive(got) ? got : 0;
}
// True when his mesh was changed here (his draws are then looked for again).
bool ForceOutfit(uintptr_t pawn) {
  auto cfg = mod::Cfg();
  if (!pawn || !cfg->GetBool("body.force_outfit", true)) return false;
  ResolveOutfit();
  if (g_of.mesh < 0) return false;
  const uintptr_t mesh = ue::Read<uintptr_t>(pawn + g_of.mesh);
  if (!mesh) return false;
  if (ue::ObjPath(pawn).rfind("01_Lighthouse", 0) == 0) {  // Level 1: his outfit noted.
    OutfitRec r;
    r.mesh = ue::ObjPath(mesh), r.meshClass = ue::ObjName(ue::ObjClass(mesh));
    if (g_of.skins >= 0) {
      const uintptr_t data = ue::Read<uintptr_t>(pawn + g_of.skins);
      const int32_t num = ue::Read<int32_t>(pawn + g_of.skins + 4);
      for (int i = 0; data && i < num && i < 16; ++i) {
        const uintptr_t m = ue::Read<uintptr_t>(data + i * 4);
        r.skins.push_back(m ? std::make_pair(ue::ObjPath(m), ue::ObjName(ue::ObjClass(m))) : std::make_pair(std::string(), std::string()));
      }
    }
    OutfitRec was;
    ReadOutfit(was);
    if (was.mesh != r.mesh || was.skins != r.skins) WriteOutfit(r), LOG_I("body", "level 1's outfit noted for every level: %s (%s), %zu skin(s)", r.mesh.c_str(), r.meshClass.c_str(), r.skins.size());
    return false;
  }
  OutfitRec r;
  if (!ReadOutfit(r)) return false;
  static uintptr_t relinkedFor = 0;  // 9h: the Sam whose skeleton was built afresh here (a fresh level's swap counts).
  const uintptr_t levelInfo = g_of.level >= 0 ? ue::Read<uintptr_t>(pawn + g_of.level) : 0;
  const bool echelon = levelInfo && g_of.samMeshAlt >= 0 && ue::ObjName(ue::ObjClass(levelInfo)) == "EchelonLevelInfo";
  if (ue::ObjPath(mesh) == r.mesh) {
    // 9h (user's clips, 2026-12-08: "loading into a game ... the hands model being completely broken. Didn't happen when fresh
    // loading a level, only when continuing game" - his hands small black shards): a loaded save already has him in level
    // 1's mesh, so nothing more was done - but the save's skins needn't be level 1's (level 1's mesh through another
    // outfit's materials is the black, blocky look 9b saw), nor the level's outfit fields (the game's own swap would put
    // its outfit back). Both are put right here too; changed skins have his draws looked for again (true).
    // 9h (user, after the skins fix: "using the continue button gave the same issue"; the log: no other skins - his mesh and
    // skins were already level 1's): what a fresh level has and a loaded save doesn't is the swap itself - Actor.SetMesh
    // builds his skeleton afresh, while a save brings back the one it stored (with whatever bone scales and turns the mod
    // had on it). So once per Sam, a loaded save's mesh is swapped to another outfit and straight back, as a fresh level's
    // is (body.outfit_relink_on_load).
    const uintptr_t lvMesh = echelon && g_of.samMesh >= 0 ? ue::Read<uintptr_t>(levelInfo + g_of.samMesh) : 0;
    const uintptr_t lvAlt = echelon ? ue::Read<uintptr_t>(levelInfo + g_of.samMeshAlt) : 0;
    if (relinkedFor != pawn) {
      relinkedFor = pawn;
      const int32_t skinCount = g_of.skins >= 0 ? ue::Read<int32_t>(pawn + g_of.skins + 4) : -1;
      LOG_I("body", "outfit on a loaded save: Sam wears %s (%d skin(s)); the level's SamMesh %s, SamMeshAlternate %s", ue::ObjPath(mesh).c_str(), skinCount,
            lvMesh ? ue::ObjPath(lvMesh).c_str() : "none", lvAlt ? ue::ObjPath(lvAlt).c_str() : "none");
      if (cfg->GetBool("body.outfit_relink_on_load", true) && g_of.link && g_of.linkMesh >= 0) {
        uintptr_t other = lvMesh && lvMesh != mesh ? lvMesh : lvAlt && lvAlt != mesh ? lvAlt : 0;
        if (!other) other = FindOrLoad(pawn, r.mesh == "ESam.SamB" ? "ESam.SamA" : "ESam.SamB", r.meshClass.empty() ? "SkeletalMesh" : r.meshClass);
        auto link = [&](uintptr_t m) {
          const uint16_t parmsSize = ue::Read<uint16_t>(g_of.link + 0x74);
          std::vector<uint8_t> parms(std::max<uint16_t>(parmsSize, 32), 0);
          memcpy(parms.data() + g_of.linkMesh, &m, sizeof m);
          if (g_of.linkKeep >= 0) parms[g_of.linkKeep] = 1;
          camera::CallFunction(pawn, g_of.link, parms.data());
          return ue::Read<uintptr_t>(pawn + g_of.mesh) == m;
        };
        if (!other) {
          LOG_W("body", "outfit on a loaded save: no other outfit to swap through - his stored skeleton kept");
        } else {
          const bool away = link(other), back = link(mesh);
          LOG_I("body", "outfit on a loaded save: %s and back to %s by Actor.%s (%s, %s) - his skeleton built afresh", ue::ObjName(other).c_str(),
                ue::ObjName(mesh).c_str(), g_of.linkName, away ? "taken" : "NOT taken", back ? "back on" : "NOT back on");
          if (!back) link(mesh);
          if (echelon && g_of.samMesh >= 0) *reinterpret_cast<uintptr_t*>(levelInfo + g_of.samMesh) = mesh;
          if (echelon) *reinterpret_cast<uintptr_t*>(levelInfo + g_of.samMeshAlt) = mesh;
          if (g_of.skins >= 0 && r.skins.empty()) *reinterpret_cast<int32_t*>(pawn + g_of.skins + 4) = 0;  // As a fresh level's.
          return true;  // His draws looked for again as the rebuilt outfit's.
        }
      }
    }
    if (echelon && g_of.samMesh >= 0) *reinterpret_cast<uintptr_t*>(levelInfo + g_of.samMesh) = mesh;
    if (echelon) *reinterpret_cast<uintptr_t*>(levelInfo + g_of.samMeshAlt) = mesh;
    if (g_of.skins < 0) return false;
    const uintptr_t data = ue::Read<uintptr_t>(pawn + g_of.skins);
    int32_t* num = reinterpret_cast<int32_t*>(pawn + g_of.skins + 4);
    std::vector<std::string> now;
    for (int i = 0; data && i < *num && i < 16; ++i) {
      const uintptr_t m = ue::Read<uintptr_t>(data + i * 4);
      now.push_back(m ? ue::ObjPath(m) : std::string());
    }
    bool same = now.size() == r.skins.size();
    for (size_t i = 0; same && i < now.size(); ++i) same = now[i] == r.skins[i].first;
    static uintptr_t fixedFor = 0;  // Once per Sam: should the game set them back each tick, he isn't set up again forever.
    if (same || fixedFor == pawn) return false;
    fixedFor = pawn;
    std::string listed;
    for (const std::string& s : now) listed += (listed.empty() ? "" : ", ") + (s.empty() ? std::string("none") : s);
    int skinsSet = 0;
    if (r.skins.empty()) {
      *num = 0;
    } else {
      for (int i = 0; data && i < *num && i < static_cast<int>(r.skins.size()); ++i) {
        const uintptr_t m = r.skins[i].first.empty() ? 0 : FindOrLoad(pawn, r.skins[i].first, r.skins[i].second);
        *reinterpret_cast<uintptr_t*>(data + i * 4) = m, ++skinsSet;
      }
      if (*num > static_cast<int32_t>(r.skins.size())) *num = static_cast<int32_t>(r.skins.size());
    }
    LOG_I("body", "Sam already wears level 1's outfit %s (a loaded save), but with %zu other skin(s) (%s): level 1's put back, %d of %zu", r.mesh.c_str(),
          now.size(), listed.c_str(), skinsSet, r.skins.size());
    return true;
  }
  static const int offController = ue::OffsetOf("Pawn", "Controller");
  const uintptr_t controller = offController >= 0 ? ue::Read<uintptr_t>(pawn + offController) : 0;
  // The ways there are, tried in turn until one takes: 9c - Actor.SetMesh (this game's LinkMesh), keeping his animation;
  // a SwitchMesh that takes a mesh; SwitchMesh(level) or SwitchMesh() with the level's alternate outfit set to level 1's.
  enum How { kLink, kSwitch, kSwitchLevel, kAlt };
  std::vector<How> ways;
  if (g_of.link && g_of.linkMesh >= 0) ways.push_back(kLink);
  if (controller && g_of.switchMesh && g_of.switchParam >= 0) ways.push_back(kSwitch);
  if (controller && echelon && g_of.switchLevel && g_of.switchLevelParam >= 0) ways.push_back(kSwitchLevel);
  if (controller && echelon && g_of.switchToAlternate) ways.push_back(kAlt);
  if (ways.empty()) {
    static bool told = false;
    if (!told) told = true, LOG_W("body", "can't put level 1's outfit on Sam: no Actor.LinkMesh/SetMesh, nor a SwitchMesh to use (the functions found are listed above)");
    return false;
  }
  const uintptr_t want = FindOrLoad(pawn, r.mesh, r.meshClass);
  if (!want) {
    LOG_W("body", "level 1's outfit %s couldn't be found or loaded: this level's own kept", r.mesh.c_str());
    return false;
  }
  if (echelon) {
    const uintptr_t lvMesh = g_of.samMesh >= 0 ? ue::Read<uintptr_t>(levelInfo + g_of.samMesh) : 0;
    const uintptr_t lvAlt = ue::Read<uintptr_t>(levelInfo + g_of.samMeshAlt);
    LOG_I("body", "outfit: this level's SamMesh %s, SamMeshAlternate %s; Sam wears %s", lvMesh ? ue::ObjName(lvMesh).c_str() : "none",
          lvAlt ? ue::ObjName(lvAlt).c_str() : "none", ue::ObjName(mesh).c_str());
  }
  static const char* const kHowNames[] = {"", "EPlayerController.SwitchMesh(mesh)", "EPlayerController.SwitchMesh(level)", "EPlayerController.SwitchMesh()"};
  bool linked = false;
  std::string by;
  for (How how : ways) {
    if (how == kSwitchLevel || how == kAlt) *reinterpret_cast<uintptr_t*>(levelInfo + g_of.samMeshAlt) = want;
    const uintptr_t fn = how == kLink ? g_of.link : how == kSwitch ? g_of.switchMesh : how == kSwitchLevel ? g_of.switchLevel : g_of.switchToAlternate;
    const uint16_t parmsSize = ue::Read<uint16_t>(fn + 0x74);
    std::vector<uint8_t> parms(std::max<uint16_t>(parmsSize, 32), 0);
    if (how == kLink) {
      memcpy(parms.data() + g_of.linkMesh, &want, sizeof want);
      if (g_of.linkKeep >= 0) parms[g_of.linkKeep] = 1;
    } else if (how == kSwitch) {
      memcpy(parms.data() + g_of.switchParam, &want, sizeof want);
    } else if (how == kSwitchLevel) {
      memcpy(parms.data() + g_of.switchLevelParam, &levelInfo, sizeof levelInfo);
    }
    camera::CallFunction(how == kLink ? pawn : controller, fn, parms.data());
    by = how == kLink ? std::string("Actor.") + g_of.linkName : kHowNames[how];
    linked = ue::Read<uintptr_t>(pawn + g_of.mesh) == want;
    if (linked) break;
    LOG_W("body", "outfit: %s didn't put %s on Sam (he wears %s)", by.c_str(), ue::ObjName(want).c_str(), ue::ObjName(ue::Read<uintptr_t>(pawn + g_of.mesh)).c_str());
  }
  // Kept if the game sets him up again (or swaps to the alternate itself).
  if (linked && echelon) {
    if (g_of.samMesh >= 0) *reinterpret_cast<uintptr_t*>(levelInfo + g_of.samMesh) = want;
    *reinterpret_cast<uintptr_t*>(levelInfo + g_of.samMeshAlt) = want;
  }
  // Its skins: written into his skin list where it has room (it isn't grown); none on level 1 - the mesh's own.
  int skinsSet = 0;
  if (linked && g_of.skins >= 0) {
    const uintptr_t data = ue::Read<uintptr_t>(pawn + g_of.skins);
    int32_t* num = reinterpret_cast<int32_t*>(pawn + g_of.skins + 4);
    if (r.skins.empty()) {
      *num = 0;
    } else {
      for (int i = 0; data && i < *num && i < static_cast<int>(r.skins.size()); ++i) {
        const uintptr_t m = r.skins[i].first.empty() ? 0 : FindOrLoad(pawn, r.skins[i].first, r.skins[i].second);
        *reinterpret_cast<uintptr_t*>(data + i * 4) = m, ++skinsSet;
      }
      if (*num > static_cast<int32_t>(r.skins.size())) *num = static_cast<int32_t>(r.skins.size());
    }
  }
  LOG_I("body", "level 1's outfit %s %s Sam (was %s, by %s); skins %d of %zu", r.mesh.c_str(), linked ? "put on" : "NOT taken by", ue::ObjName(mesh).c_str(),
        by.c_str(), skinsSet, r.skins.size());
  if (linked) relinkedFor = pawn;  // 9h: a fresh swap - nothing more to rebuild.
  return linked;
}
}  // namespace

// His gear hidden while it's on him (re-listed every 2 s; a gun or the knife taken off shows again).
void HideGear(uintptr_t pawn) {
  static int offBase = ue::OffsetOf("Actor", "Base");
  {  // 9b: looked up again every 2 s while missing (a launch could miss it, and gear then stayed shown all session).
    static DWORD lastTry = 0;
    if (g_hands.hiddenWord == -1 && GetTickCount() - lastTry > 2000) lastTry = GetTickCount(), g_hands.hiddenWord = -2;
  }
  if (g_hands.hiddenWord == -2) {
    const uintptr_t prop = ue::FindProperty("Actor", "bHidden");
    g_hands.hiddenWord = prop ? ue::PropertyOffset(prop) : -1;
    if (!prop) LOG_W("body", "gear: Actor.bHidden not found yet (looked for again)");
    g_hands.hiddenMask = prop ? ue::Read<uint32_t>(prop + ue::GetLayout().propOffset + 0x10) : 0;
  }
  if (offBase < 0) return;
  // 8h (user: "Guards still turning invisible after grabbing them"; and held throwables vanishing): a guard held is based
  // on Sam, and so is a picked-up item - both were taken for his gear and hidden. Pawns (Actor.bIsPawn) and his hand
  // item are never hidden here.
  static int pawnWord = -2;
  static uint32_t pawnMask = 0;
  {  // 9b: again every 2 s while missing.
    static DWORD lastTry = 0;
    if (pawnWord == -1 && GetTickCount() - lastTry > 2000) lastTry = GetTickCount(), pawnWord = -2;
  }
  if (pawnWord == -2) {
    const uintptr_t prop = ue::FindProperty("Actor", "bIsPawn");
    pawnWord = prop ? ue::PropertyOffset(prop) : -1;
    pawnMask = prop ? ue::Read<uint32_t>(prop + ue::GetLayout().propOffset + 0x10) : 0;
    LOG_I("body", "gear: Actor.bIsPawn %s", pawnWord >= 0 ? "found" : "MISSING");
  }
  static const int offHandItem = ue::OffsetOf("EPawn", "HandItem");
  const uintptr_t handItem = offHandItem >= 0 ? ue::Read<uintptr_t>(pawn + offHandItem) : 0;
  // 9b (user's clip: "the knife floating in front of me if I walk back"): the sheathed knife is still the game's hand item,
  // so it was kept shown on his folded-away body - a knife in the air before the view. Sheathed, it's gear (hidden).
  const uintptr_t knife = takedown::KnifeActor();
  const bool knifeAway = knife && !takedown::KnifeDrawn();
  auto notGear = [&](uintptr_t a) {
    if (knifeAway && a == knife) return false;
    return a == handItem || (pawnWord >= 0 && pawnMask && (ue::Read<uint32_t>(a + pawnWord) & pawnMask));
  };
  // 9e (user's clips: "a black field at the bottom of my vision ... if I look down", with his goggles showing on it): his
  // goggles (EGoggle) are his gear whether or not they're based on him - his Owner is enough.
  static const int offOwner = ue::OffsetOf("Actor", "Owner");
  const bool hideGoggles = mod::Cfg()->GetBool("body.hide_goggles", true);
  auto onSam = [&](uintptr_t a) {
    if (ue::Read<uintptr_t>(a + offBase) == pawn) return true;
    return hideGoggles && offOwner >= 0 && ue::Read<uintptr_t>(a + offOwner) == pawn && ue::ObjName(ue::ObjClass(a)) == "EGoggle";
  };
  if (GetTickCount() - g_hands.gearScan > 2000) {
    g_hands.gearScan = GetTickCount();
    const size_t had = g_hands.gear.size();
    for (int i = 0, n = ue::ObjectCount(); i < n; ++i) {
      const uintptr_t o = ue::ObjectAt(i);
      if (o && o != pawn && onSam(o) && IsActorObj(o) && !notGear(o) &&
          std::find(g_hands.gear.begin(), g_hands.gear.end(), o) == g_hands.gear.end())
        g_hands.gear.push_back(o);
    }
    if (g_hands.gear.size() != had) {  // 9e: what is hidden, once per change.
      std::string names;
      for (uintptr_t a : g_hands.gear)
        if (ue::IsLive(a)) names += " " + ue::ObjName(ue::ObjClass(a));
      LOG_I("body", "his gear hidden (%zu):%s", g_hands.gear.size(), names.c_str());
    }
  }
  for (uintptr_t a : g_hands.gear)
    if (ue::IsLive(a)) SetHiddenBit(a, onSam(a) && !notGear(a));
}

bool BoneFrame(uintptr_t pawn, int32_t bone, xrmath::Vec3& o, xrmath::Vec3 ax[3]) {
  struct {
    int32_t bone;
    uint32_t forceRefresh;
    float c[12];
  } p{bone, 1, {}};
  if (bone < 0 || !camera::CallFunction(pawn, g_fn.boneCoords, &p)) return false;
  o = {p.c[0], p.c[1], p.c[2]};
  for (int k = 0; k < 3; ++k) ax[k] = {p.c[3 + 3 * k], p.c[4 + 3 * k], p.c[5 + 3 * k]};
  return true;
}

// A grip axis by name ("x", "-z" ...) in the world.
xrmath::Vec3 GripAxis(const std::string& s, const xrmath::Vec3 g[3]) {
  const int i = s.back() == 'x' ? 0 : s.back() == 'y' ? 1 : 2;
  return s[0] == '-' ? xrmath::Vec3{-g[i].x, -g[i].y, -g[i].z} : g[i];
}

handpal::Targets AllHidden() {
  handpal::Targets t;
  t.on = true, t.hidden = true;
  return t;
}

// 7q: the finger controls (below), also used to probe the fingers.
bool ResolveFingers();
void TurnBone(uintptr_t pawn, int32_t bone, const int32_t rot[3], int space, float alpha);
int FingerAxisIndex();

// 8h (user: "I want it so the hand actually grab the pole it self ... have the hand snap to the position of the pole"):
// a grab's anchor (world points: the grip point and its x, y, z axes) moved onto the thing gripped. Where that is comes
// from Sam's own animated hand at that moment (his grab animation holds it - the contact taken halfway from his wrist to
// his middle finger's knuckle), and which way it runs from his facing: a horizontal pipe along it, a vertical pipe up,
// a ledge's edge and a ladder's rungs across it. The grip slides onto that line at the point nearest the controller and
// turns (the least it can) so the line runs through the fist (the grip's z axis: the controller handle's line).
// 9d: ledges, pipes and ladders get the thing's own fixed frame (SnapToHold), not the controller's or Sam's animated hand's.
bool FixedFrame() { return mod::Cfg()->GetBool("body.lock_fixed_frame", true); }

void SnapToHold(uintptr_t pawn, int hand, const char* grab, xrmath::Vec3 world[4]) {
  using xrmath::Vec3;
  static int32_t mid[2] = {-2, -2};
  if (mid[hand] == -2) mid[hand] = NameIndex(hand ? "B R Finger2" : "B L Finger2");
  static const int offRot = ue::OffsetOf("Actor", "Rotation");
  Vec3 wrist, knuckle, ax[3];
  if (offRot < 0 || !BoneFrame(pawn, g_hands.bones[hand], wrist, ax) || !BoneFrame(pawn, mid[hand], knuckle, ax)) return;
  const Vec3 contact = xrmath::Scale(AddV(wrist, knuckle), 0.5);
  const double yaw = ue::Read<int32_t>(pawn + offRot + 4) / xrmath::kUnitsPerRadian;
  const Vec3 facing{std::cos(yaw), std::sin(yaw), 0}, across{-std::sin(yaw), std::cos(yaw), 0};
  const std::string& st = g_controllerNow ? comfort::LiveState(g_controllerNow) : std::string();
  const Vec3 line = std::strcmp(grab, "pipe") == 0 ? (st == "s_Pipe" ? Vec3{0, 0, 1} : facing) : across;
  // Onto the line: the contact point, moved along the line to where the controller is.
  Vec3 snapped = AddV(contact, xrmath::Scale(line, xrmath::Dot(xrmath::Sub(world[0], contact), line)));
  // 8p (user: "the hands reach way too far when going on a ladder, have the hand attach to the nearest grabbable object on
  // the ladder"; the log: hands moved up to 122 units onto the rung his animation held): on a ladder, the rung nearest the
  // controller - his animated hand's rung moved up or down by whole rungs (body.ladder_rung_units apart).
  if (std::strcmp(grab, "ladder") == 0) {
    const double rung = std::max(1.0, mod::Cfg()->GetFloat("body.ladder_rung_units", 32));
    const double dz = std::round((world[0].z - contact.z) / rung) * rung;
    snapped.z += dz;
    // 9b (user: "Make it so the hands attach to the ladder the way sams actual hands would"): the hand takes the pose his
    // own ladder animation gives it - his hand's frame as animated (from the wrist the middle finger forward, the thumb its
    // side) and its place on the rung - only moved up or down by whole rungs to the one nearest the controller. The grip
    // frame is the one that frame maps onto (HandsTick: forward = -z, thumb = +y), its point the wrist less the hand's
    // own offsets (body.hand_back/up/out_cm), so the drawn hand lands on his animated one.
    static int32_t thumbBone[2] = {-2, -2};
    if (thumbBone[hand] == -2) thumbBone[hand] = NameIndex(hand ? "B R Finger0" : "B L Finger0");
    Vec3 thumb, tax[3];
    const double upc = xrmath::Length(xrmath::Sub(world[3], world[0])) / 10.0;  // World units per cm (10 cm apart).
    if (!FixedFrame() && mod::Cfg()->GetBool("body.ladder_sam_hands", true) && upc > 1e-6 && BoneFrame(pawn, thumbBone[hand], thumb, tax)) {
      const Vec3 sf = xrmath::Normalize(xrmath::Sub(knuckle, wrist));
      Vec3 tw = xrmath::Sub(thumb, wrist);
      tw = xrmath::Normalize(xrmath::Sub(tw, xrmath::Scale(sf, xrmath::Dot(tw, sf))));
      const Vec3 g2 = xrmath::Scale(sf, -1), g1 = tw, g0 = xrmath::Cross(g1, g2);
      auto cfg = mod::Cfg();
      const double mirror = hand == 0 ? -1 : 1;
      const Vec3 wristWant{wrist.x, wrist.y, wrist.z + dz};
      const Vec3 off = AddV(AddV(xrmath::Scale(g2, cfg->GetFloat("body.hand_back_cm", 7) * upc), xrmath::Scale(g1, cfg->GetFloat("body.hand_up_cm", 0) * upc)),
                            xrmath::Scale(g0, cfg->GetFloat("body.hand_out_cm", 0) * upc * mirror));
      const Vec3 p = xrmath::Sub(wristWant, off);
      LOG_I("hands", "%s hand onto the ladder as Sam holds it: %.1f units from the controller, %+.0f rungs", hand ? "right" : "left",
            xrmath::Length(xrmath::Sub(p, world[0])), dz / rung);
      world[0] = p;
      world[1] = AddV(p, xrmath::Scale(g0, 10 * upc)), world[2] = AddV(p, xrmath::Scale(g1, 10 * upc)), world[3] = AddV(p, xrmath::Scale(g2, 10 * upc));
      return;
    }
  }
  Vec3 e[3];
  for (int i = 0; i < 3; ++i) e[i] = xrmath::Sub(world[i + 1], world[0]);
  // 9d (user: "for scalable objects like ledges and ladders and pipes they have one fixed hand position so I can adjust that
  // in the model viewer"; "I don't think the model viewer for the ladders is right"): the hand's frame came from the
  // controller as it was held (ledges, pipes) or from Sam's animated hand (ladders), so the same saved adjustment gave a
  // different hand each grab - and the viewer, which draws the thing gripped along the frame's z, drew a ladder askew. Now
  // the frame is the thing's own: at the point on it nearest the controller (a ladder: the nearest rung), z along it
  // (ledge edge / rung: across Sam, a pipe: along it), y up (a vertical pipe: towards Sam), x across. The hand is then only
  // where the viewer's saved adjustment (body.lock_<grab>_<l|r>_*) puts it in that frame - the same every time.
  if (FixedFrame()) {
    const double unit = xrmath::Length(e[0]);
    const bool vertical = std::fabs(line.z) > 0.7;
    Vec3 z = xrmath::Normalize(line);
    Vec3 y = vertical ? xrmath::Scale(facing, -1) : Vec3{0, 0, 1};
    // 9e (user: "when scaling pipes ... one set spot for each hand no matter the orientation you face ... your hand would
    // grab the exact same way even if it wouldn't make sense"): a pipe is round, so the frame may turn about it or face
    // the other way along it and the hand (and the viewer's adjustment in that frame) still sits on it. The pipe's frame
    // is turned to match the controller: along the pipe the way the fist points, around it the way the hand is turned.
    // Held as the default pose was made, it is that pose; turned round, the hand grips from that side.
    if (std::strcmp(grab, "pipe") == 0 && mod::Cfg()->GetBool("body.pipe_grip_follows_hand", true) && unit > 1e-6) {
      const Vec3 cz = xrmath::Scale(e[2], 1.0 / unit), cy = xrmath::Scale(e[1], 1.0 / unit), y0 = y;
      const bool reversed = xrmath::Dot(cz, z) < -0.3;
      if (reversed) z = xrmath::Scale(z, -1);
      const Vec3 yAround = xrmath::Sub(cy, xrmath::Scale(z, xrmath::Dot(cy, z)));
      if (xrmath::Length(yAround) > 0.3) y = xrmath::Normalize(yAround);
      const double around = std::atan2(xrmath::Dot(xrmath::Cross(y0, y), z), xrmath::Dot(y0, y)) * 180.0 / xrmath::kPi;
      LOG_I("hands", "%s hand onto the pipe: its frame turned to the hand (%s along it, %.0f deg around it)", hand ? "right" : "left",
            reversed ? "reversed" : "as made", around);
    }
    y = xrmath::Normalize(xrmath::Sub(y, xrmath::Scale(z, xrmath::Dot(y, z))));
    const Vec3 x = xrmath::Normalize(xrmath::Cross(y, z));
    world[1] = AddV(snapped, xrmath::Scale(x, unit)), world[2] = AddV(snapped, xrmath::Scale(y, unit)), world[3] = AddV(snapped, xrmath::Scale(z, unit));
    LOG_I("hands", "%s hand onto the %s: its fixed frame, %.1f units from the controller", hand ? "right" : "left", grab, xrmath::Length(xrmath::Sub(snapped, world[0])));
    world[0] = snapped;
    return;
  }
  // 9c (user's clip: "find what is causing the hands to grab the ledge upside down and disable that"): on a ledge, the
  // turn below - the shortest one taking the fist's axis along the edge - rolled the hand over whenever the controller was
  // held across it (a pillar's corner). On a ledge the hand only moves onto the edge now, turned as the controller is
  // (body.ledge_snap_turn to turn it again).
  // 9d (user's clip: "upside down hand grabbing still happens, fix it so it only happens in the upright orientation"): kept
  // as the controller was, a hand held rolled over gripped rolled over. On a ledge the hand is now always upright: palm
  // down on the edge, fingers along the controller's heading (level, dipped body.ledge_hand_dip_deg over the edge), thumb
  // inwards - the grip frame as HandsTick maps it (forward = -z, thumb = +y).
  if (std::strcmp(grab, "ledge") == 0 && mod::Cfg()->GetBool("body.ledge_upright", true)) {
    const double unit = xrmath::Length(e[0]);  // The axes' length (10 cm in world units).
    Vec3 fwd{-e[2].x, -e[2].y, 0};
    fwd = xrmath::Length(fwd) > 0.2 * unit ? xrmath::Normalize(fwd) : facing;
    const double dip = mod::Cfg()->GetFloat("body.ledge_hand_dip_deg", 15) * xrmath::kPi / 180.0;
    const Vec3 fingers{fwd.x * std::cos(dip), fwd.y * std::cos(dip), -std::sin(dip)};
    const Vec3 right{-fwd.y, fwd.x, 0};  // (UE: +Y is right of +X.)
    // 9d (user's clip: "they're upside down by default"): the thumb the other way round - in this frame a right hand's thumb
    // points right (and a left's left) for the palm to face down. body.ledge_upright_flip turns it over again.
    const bool flip = mod::Cfg()->GetBool("body.ledge_upright_flip", false);
    const Vec3 thumb = (hand == 1) != flip ? right : xrmath::Scale(right, -1);
    const Vec3 g2 = xrmath::Scale(fingers, -1), g1 = thumb, g0 = xrmath::Cross(g1, g2);
    world[1] = AddV(snapped, xrmath::Scale(g0, unit)), world[2] = AddV(snapped, xrmath::Scale(g1, unit)), world[3] = AddV(snapped, xrmath::Scale(g2, unit));
    LOG_I("hands", "%s hand onto the ledge: moved %.1f units to it, upright", hand ? "right" : "left", xrmath::Length(xrmath::Sub(snapped, world[0])));
    world[0] = snapped;
    return;
  }
  if (std::strcmp(grab, "ledge") == 0 && !mod::Cfg()->GetBool("body.ledge_snap_turn", false)) {
    for (int i = 0; i < 3; ++i) world[i + 1] = AddV(snapped, e[i]);
    LOG_I("hands", "%s hand onto the ledge: moved %.1f units to it (not turned)", hand ? "right" : "left", xrmath::Length(xrmath::Sub(snapped, world[0])));
    world[0] = snapped;
    return;
  }
  // The turn taking the grip's z axis onto the line (either way along it, whichever is nearer).
  const double len = xrmath::Length(e[2]);
  if (len < 1e-6) return;
  const Vec3 z = xrmath::Scale(e[2], 1.0 / len);
  const Vec3 want = xrmath::Dot(z, line) < 0 ? xrmath::Scale(line, -1) : line;
  const Vec3 c = xrmath::Cross(z, want);
  const double s = xrmath::Length(c), co = std::clamp(xrmath::Dot(z, want), -1.0, 1.0);
  for (int i = 0; i < 3; ++i) {
    Vec3 v = e[i];
    if (s > 1e-6) {  // Rodrigues: v cos + (k x v) sin + k (k . v)(1 - cos), k the turn's axis.
      const Vec3 kx = xrmath::Scale(c, 1.0 / s);
      v = AddV(AddV(xrmath::Scale(v, co), xrmath::Scale(xrmath::Cross(kx, v), s)), xrmath::Scale(kx, xrmath::Dot(kx, v) * (1 - co)));
    }
    world[i + 1] = AddV(snapped, v);
  }
  LOG_I("hands", "%s hand onto the %s: moved %.1f units to it", hand ? "right" : "left", grab, xrmath::Length(xrmath::Sub(snapped, world[0])));
  world[0] = snapped;
}

// 8k: body.pose_<what>_<l|r>_<finger>_<knuckle|tip>, built once per name (read every tick).
const std::string& PoseKey(const char* what, int hand, int finger, int joint) {
  static const char* const kFingers[] = {"thumb", "index", "middle", "ring"};
  static std::vector<std::pair<std::string, std::string[16]>> cache;
  for (auto& e : cache)
    if (e.first == what) return e.second[hand * 8 + finger * 2 + joint];
  auto& e = cache.emplace_back();
  e.first = what;
  for (int h = 0; h < 2; ++h)
    for (int f = 0; f < 4; ++f)
      for (int j = 0; j < 2; ++j) e.second[h * 8 + f * 2 + j] = std::string("body.pose_") + what + (h ? "_r_" : "_l_") + kFingers[f] + (j ? "_tip" : "_knuckle");
  return e.second[hand * 8 + finger * 2 + joint];
}

void HandsTick(uintptr_t pawn) {
  auto cfg = mod::Cfg();
  if (pawn != g_hands.pawn) {
    ShowGear();
    handpal::Reset();
    g_hands = Hands{};
    g_hands.pawn = pawn;
    // 9b: level 1's outfit on him first, so his hands are found and measured as that. 9c: normally done before he's shown
    // (OnPlayerTick); if it only takes now, his draws are looked for again as the new outfit's and he's set up afresh.
    if (ForceOutfit(pawn)) {
      g_redetect = true, g_hands.pawn = 0;
      return;
    }
    for (int i = 0; i < handpal::kProbeCount; ++i) g_hands.bones[i] = NameIndex(kProbeBones[i]), g_hands.fit[i] = NameIndex(kFitBones[i]);
    Scale(pawn, 0, g_fn.head, 1.f), Scale(pawn, 1, g_fn.lThigh, 1.f), Scale(pawn, 2, g_fn.rThigh, 1.f);  // The old hide scales off.
    handpal::Publish(AllHidden());  // Hidden until his hands are ready (the probes read the game's own values).
    // 8m: back from an alt-tab, the same Sam: his hands as probed before it, no new probes.
    if (pawn == g_keptPawn && handpal::Restore()) {
      g_hands.phase = 3;
      LOG_I("hands", "Sam's hands ready (as probed before the game's device was made again)");
    }
    g_keptPawn = 0;
  }
  HideGear(pawn);
  ++g_hands.ticks;
  // 9d (user's clip: in the optic cable "make it so the hand models that appeared during that don't appear either"): the
  // headset is the cable's camera then - Sam's hands (at the controllers) would float in front of it. Hidden till it ends.
  if (g_hands.phase == 3 && camera::OpticView()) {
    handpal::Publish(AllHidden());
    return;
  }
  if (g_hands.phase == 0) {  // Let his body be drawn (and his buffers found) first.
    if (g_hands.ticks > 12) {
      // 8o: his hands as measured in an earlier session (the same outfit), so the hand editor and the game share one reference.
      if (cfg->GetBool("body.save_probes", true) && handpal::RestoreSaved(MeasureKey(pawn))) {
        g_hands.phase = 3;
        LOG_I("hands", "Sam's hands ready (as measured in an earlier session: %s, sam_hands.bin)", MeasureKey(pawn).c_str());
        return;
      }
      g_hands.phase = 1, g_hands.probe = 0, g_hands.ticks = 0;  // 7z: sooner (was 30).
    }
    return;
  }
  if (g_hands.phase == 1) {  // Probes: each bone at half scale until 8 samples (both eyes) are in.
    const int p = g_hands.probe;
    // 7q: a finger is probed by turning it (45 degrees about the finger axis); scaling one showed in no slot.
    const bool finger = p >= handpal::kLFinger0 && ResolveFingers();
    if (g_hands.ticks == 1) {
      xrmath::Vec3 bone, parent, ax[3];
      BoneFrame(pawn, g_hands.bones[p], bone, ax);
      BoneFrame(pawn, g_hands.fit[p], parent, ax);
      if (finger) {
        int32_t rot[3] = {0, 0, 0};
        rot[FingerAxisIndex()] = 8192;
        TurnBone(pawn, g_hands.bones[p], rot, 0, 1.f);
      } else {
        Scale(pawn, 0, g_hands.bones[p], 0.5f);
      }
      handpal::SetProbe(p, bone, parent);
    } else if ((handpal::ProbeSamples(p) >= 2 && g_hands.ticks > 4) || g_hands.ticks > 30) {  // 8j: sooner (was > 6 and 45).
      if (g_hands.ticks > 30) LOG_D("hands", "probe %s: gave up after %d ticks", kProbeBones[p], g_hands.ticks);
      if (finger) {
        const int32_t zero[3] = {0, 0, 0};
        TurnBone(pawn, g_hands.bones[p], zero, 0, 0.f);
      } else {
        Scale(pawn, 0, g_hands.bones[p], 1.f);
      }
      handpal::SetProbe(-1);
      if (handpal::ProbeSamples(p) == 0) LOG_W("hands", "probe %s: no palette slot changed", kProbeBones[p]);
      if (++g_hands.probe >= handpal::kProbeCount) g_hands.phase = 2;
      // 8j (level 7: every probe "no palette slot changed" - the draws taken for his were not his): neither hand moved any of
      // them, so he is looked for afresh rather than probing on for nothing.
      if (g_hands.probe == handpal::kRHand + 1 && handpal::ProbeSamples(handpal::kLHand) == 0 && handpal::ProbeSamples(handpal::kRHand) == 0) {
        LOG_W("hands", "neither hand showed in the draws taken for Sam's: looking for his draws afresh");
        g_redetect = true;
      }
      g_hands.ticks = -3;  // A few ticks for the scale to come back before the next probe (8j: 4, was 6).
    }
    return;
  }
  if (g_hands.phase == 2) {  // 6n: the probes only find his hand and arm slots; the shader's own transform aligns him.
    handpal::Fit();  // (Logged for comparison only.)
    g_hands.phase = 3;
    LOG_I("hands", "Sam's hands ready");
    if (cfg->GetBool("body.save_probes", true)) handpal::SaveCurrent(MeasureKey(pawn));  // 8o.
  }
  if (g_hands.phase != 3) return;
  {  // 8o: saved again a minute in (his palm against his hand bone keeps being learned while his hand is still).
    static uintptr_t savedFor = 0, timingFor = 0;
    static DWORD readyAt = 0;
    if (timingFor != pawn) timingFor = pawn, readyAt = GetTickCount();
    if (savedFor != pawn && GetTickCount() - readyAt > 60000 && cfg->GetBool("body.save_probes", true)) handpal::SaveCurrent(MeasureKey(pawn)), savedFor = pawn;
    // 8p: and 10 s after a finger's open pose was learned (at most every 10 s), so the next load starts from it.
    static DWORD learnedSaveAt = 0;
    if (handpal::LearnedSinceSave() && GetTickCount() - learnedSaveAt > 10000 && cfg->GetBool("body.save_probes", true))
      learnedSaveAt = GetTickCount(), handpal::SaveCurrent(MeasureKey(pawn));
  }
  {  // 9b (user: "Whatever models I set for level 1 I want to appear in each level"): with no gloves saved for every level,
     // level 1's (the Lighthouse) are saved by themselves, 5 s into play with his hands ready - the same as "USE THESE
     // HANDS ON EVERY LEVEL" (which still replaces them). body.glove_auto_level1 off: only by that button.
    static uintptr_t triedFor = 0;
    static DWORD readyAt = 0;
    static uintptr_t timingFor = 0;
    if (timingFor != pawn) timingFor = pawn, readyAt = GetTickCount();
    if (triedFor != pawn && GetTickCount() - readyAt > 5000 && cfg->GetBool("body.glove_auto_level1", true) && cfg->GetBool("body.glove_swap", false) &&
        g_controllerNow && comfort::LiveState(g_controllerNow) == "s_PlayerWalking") {
      triedFor = pawn;
      if (ue::ObjPath(pawn).rfind("01_Lighthouse", 0) == 0 && !gloveswap::HaveSaved() && !gloveswap::SavePending()) {
        LOG_I("gloves", "level 1 and no gloves saved for every level yet: these are saved as the ones for every level");
        gloveswap::RequestSave();
      }
    }
  }
  // Each hand: from its bone now to the controller (bone axes from grip axes, live settings), in the world.
  handpal::Targets t;
  t.on = true, t.hidden = false;
  t.debug = static_cast<int>(cfg->GetFloat("body.hand_debug", 0));
  xrmath::Vec3 headO, headAx[3];
  BoneFrame(pawn, g_hands.bones[handpal::kHead], headO, headAx);
  t.rest = headO;
  for (int k = 0; k < 2; ++k) {
    xrmath::Vec3 bo, bx[3];
    xr::HeadPose gp = xr::Hand(k).grip;
    // 8m: the hand's own offset (not with a gun, knife or throwable in it: those are placed on the controller).
    if (g_handAdjust.on && g_handAdjust.what[k] == 0 && g_handAdjust.frozen[k].valid) gp = g_handAdjust.frozen[k];
    else if (gp.valid && OffsetWhat(k) == 0) gp = Offset(gp, OffsetOf(0, k));  // (A gun hand's offset is in xr::Hand already.)
    {  // 7z: on the SC-20K's front, the hand is locked onto its front grip.
      xrmath::Quat sq;
      xrmath::Vec3 st;
      if (gp.valid && weapons::SupportGripPose(k, sq, st)) gp.orientation = sq, gp.position = st;
    }
    // 8h (user: "the hand itself is actually locked to the pole until you let go"): lock_mode "anchor" - a hand gripping a
    // ledge, pipe or ladder stays at the spot in the world where it took hold (its controller pose then) until the grip
    // opens; the climbing itself is unchanged. Kept as world points, mapped back to tracking space each tick.
    bool anchored = false;
    bool anchorFrame = false;  // 8h: the anchor's snapped frame and offset (for the editor's capture).
    const char* anchorGrab = nullptr;
    handpal::Affine anchorWorld, anchorOff;
    {
      input::HandControls hc[2];
      xr::Controls(hc);
      const char* grab = gp.valid ? LockGrab(k, hc[k].grip) : nullptr;
      const bool anchorMode = cfg->GetEnum("body.lock_mode", "anchor") == "anchor";
      if (grab && anchorMode && std::strcmp(grab, "guard") != 0 && std::strcmp(grab, "carry") != 0) {
        Anchor& a = g_anchor[k];
        if (!a.on || a.grab != grab) {
          // Taken where the hand is shown: the controller, or (still gliding back from the last grab) where it is now.
          const xr::HeadPose src = a.blend > 0 && a.shownValid ? a.shown : gp;
          const xrmath::Vec3 pts[4] = {src.position, AddV(src.position, xrmath::Rotate(src.orientation, {0.1, 0, 0})),
                                       AddV(src.position, xrmath::Rotate(src.orientation, {0, 0.1, 0})),
                                       AddV(src.position, xrmath::Rotate(src.orientation, {0, 0, 0.1}))};
          bool ok = true;
          for (int i = 0; i < 4 && ok; ++i) ok = camera::TrackingToWorld(pts[i], a.world[i]);
          if (ok && cfg->GetBool("body.lock_snap", true)) SnapToHold(pawn, k, grab, a.world);  // Onto the thing gripped.
          a.on = ok, a.grab = grab, a.haveWorld = a.haveWorld || ok;
          if (ok) LOG_I("hands", "%s hand anchored on the %s", k ? "right" : "left", grab);
        }
        anchored = a.on;
      } else {
        g_anchor[k].on = false;
      }
      // 8h (user: "Ease in, no snap"): the hand glides between the controller and its anchor (comfort.lock_ease_s each
      // way) - out of the grab back to the controller when the grip opens, instead of jumping there.
      Anchor& a = g_anchor[k];
      static LARGE_INTEGER last[2] = {}, freq{};
      if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
      LARGE_INTEGER now;
      QueryPerformanceCounter(&now);
      const double dt = last[k].QuadPart ? std::min(0.1, double(now.QuadPart - last[k].QuadPart) / freq.QuadPart) : 0.0;
      last[k] = now;
      const double ease = std::max(0.01, cfg->GetFloat("comfort.lock_ease_s", 0.2));
      a.blend = std::clamp(a.blend + (anchored ? dt : -dt) / ease, 0.0, 1.0);
      if (!a.haveWorld) a.blend = 0;
      xrmath::Vec3 tp[4];
      bool ok = a.blend > 0;
      for (int i = 0; i < 4 && ok; ++i) ok = camera::WorldToTracking(a.world[i], tp[i]);
      if (ok) {
        const xrmath::Vec3 x = xrmath::Normalize(xrmath::Sub(tp[1], tp[0])), y0 = xrmath::Sub(tp[2], tp[0]);
        const xrmath::Vec3 y = xrmath::Normalize(xrmath::Sub(y0, xrmath::Scale(x, xrmath::Dot(y0, x))));
        xrmath::Quat aq = xrmath::QuatFromBasis(x, y, xrmath::Cross(x, y));
        xrmath::Vec3 at = tp[0];
        {  // The grab's offset (the 3D editor, body.lock_<grab>_<l|r>_*), in the snapped grip's own frame.
          anchorFrame = a.grab != nullptr;
          anchorGrab = a.grab;
          for (int r = 0; r < 3; ++r) {  // The snapped frame in the world (columns: x, y, z), for the editor's capture.
            const xrmath::Vec3 col = xrmath::Normalize(xrmath::Sub(a.world[r + 1], a.world[0]));
            for (int i = 0; i < 3; ++i) anchorWorld.m[i][r] = (&col.x)[i];
          }
          anchorWorld.t[0] = a.world[0].x, anchorWorld.t[1] = a.world[0].y, anchorWorld.t[2] = a.world[0].z;
          if (a.grab) {
            const std::string key = std::string("body.lock_") + a.grab + (k == 0 ? "_l_" : "_r_");
            xrmath::Quat oq{cfg->GetFloat(key + "qx", 0), cfg->GetFloat(key + "qy", 0), cfg->GetFloat(key + "qz", 0), cfg->GetFloat(key + "qw", 1)};
            const double on = std::sqrt(oq.x * oq.x + oq.y * oq.y + oq.z * oq.z + oq.w * oq.w);
            oq = on > 1e-6 ? xrmath::Quat{oq.x / on, oq.y / on, oq.z / on, oq.w / on} : xrmath::Quat{0, 0, 0, 1};
            const xrmath::Vec3 ot{cfg->GetFloat(key + "x", 0) / 100, cfg->GetFloat(key + "y", 0) / 100, cfg->GetFloat(key + "z", 0) / 100};
            at = AddV(at, xrmath::Rotate(aq, ot));
            aq = xrmath::Mul(aq, oq);
            const xrmath::Vec3 cols[3] = {xrmath::Rotate(oq, {1, 0, 0}), xrmath::Rotate(oq, {0, 1, 0}), xrmath::Rotate(oq, {0, 0, 1})};
            for (int r = 0; r < 3; ++r)
              for (int c2 = 0; c2 < 3; ++c2) anchorOff.m[r][c2] = (&cols[c2].x)[r];
            anchorOff.t[0] = ot.x, anchorOff.t[1] = ot.y, anchorOff.t[2] = ot.z;
          }
        }
        const double s = a.blend * a.blend * (3 - 2 * a.blend);  // Smoothstep.
        xrmath::Quat cq = gp.orientation;
        if (cq.x * aq.x + cq.y * aq.y + cq.z * aq.z + cq.w * aq.w < 0) cq = {-cq.x, -cq.y, -cq.z, -cq.w};
        xrmath::Quat q{cq.x + (aq.x - cq.x) * s, cq.y + (aq.y - cq.y) * s, cq.z + (aq.z - cq.z) * s, cq.w + (aq.w - cq.w) * s};
        const double n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
        gp.orientation = n > 1e-9 ? xrmath::Quat{q.x / n, q.y / n, q.z / n, q.w / n} : aq;
        gp.position = {gp.position.x + (at.x - gp.position.x) * s, gp.position.y + (at.y - gp.position.y) * s,
                       gp.position.z + (at.z - gp.position.z) * s};
      }
      anchored = ok && a.blend >= 0.999;  // Fully on its anchor: kept still in the world at each draw too.
      a.shown = gp, a.shownValid = gp.valid;
    }
    t.worldFixed[k] = anchored;
    xrmath::Vec3 p, g[3];
    bool ok = gp.valid && BoneFrame(pawn, g_hands.bones[k], bo, bx) && camera::TrackingToWorld(gp.position, p);
    double upc = 1;  // World units per cm.
    for (int a = 0; ok && a < 3; ++a) {
      const xrmath::Vec3 e{a == 0 ? 0.1 : 0, a == 1 ? 0.1 : 0, a == 2 ? 0.1 : 0};
      xrmath::Vec3 w;
      ok = camera::TrackingToWorld(AddV(gp.position, xrmath::Rotate(gp.orientation, e)), w);
      g[a] = xrmath::Sub(w, p);
      upc = xrmath::Length(g[a]) / 10.0;
      g[a] = xrmath::Normalize(g[a]);
    }
    if (!ok) {  // No controller: the hand is collapsed with the rest.
      for (auto& row : t.hand[k].m) row[0] = row[1] = row[2] = 0;
      t.hand[k].t[0] = t.rest.x, t.hand[k].t[1] = t.rest.y, t.hand[k].t[2] = t.rest.z;
      t.wrist[k] = t.rest;
      continue;
    }
    // 6p: his hand's direction from his own fingers (no guessing at the bone's axes): from the wrist, the middle finger is
    // forward and the thumb is its side. Matched to the controller: forward out of the fist (grip -Z), thumb up (+Y).
    const char* lr = k == 0 ? "L" : "R";
    static int32_t fingerBones[2][2] = {{-2, -2}, {-2, -2}};  // [hand][middle, thumb], looked up once.
    if (fingerBones[k][0] == -2)
      fingerBones[k][0] = NameIndex((std::string("B ") + lr + " Finger2").c_str()), fingerBones[k][1] = NameIndex((std::string("B ") + lr + " Finger0").c_str());
    xrmath::Vec3 mid, thumb, unused[3];
    if (!BoneFrame(pawn, fingerBones[k][0], mid, unused) || !BoneFrame(pawn, fingerBones[k][1], thumb, unused))
      continue;
    const xrmath::Vec3 sf = xrmath::Normalize(xrmath::Sub(mid, bo));
    xrmath::Vec3 st = xrmath::Sub(thumb, bo);
    st = xrmath::Normalize(xrmath::Sub(st, xrmath::Scale(sf, xrmath::Dot(st, sf))));
    const xrmath::Vec3 S[3] = {sf, st, xrmath::Cross(sf, st)};
    const xrmath::Vec3 gf = xrmath::Scale(g[2], -1), gu = xrmath::Normalize(xrmath::Sub(g[1], xrmath::Scale(gf, xrmath::Dot(g[1], gf))));
    const xrmath::Vec3 G[3] = {gf, gu, xrmath::Cross(gf, gu)};
    const double mirror = k == 0 ? -1 : 1;
    const xrmath::Vec3 wrist = AddV(p, AddV(AddV(xrmath::Scale(g[2], cfg->GetFloat("body.hand_back_cm", 7) * upc),
                                                 xrmath::Scale(g[1], cfg->GetFloat("body.hand_up_cm", 0) * upc)),
                                            xrmath::Scale(g[0], cfg->GetFloat("body.hand_out_cm", 0) * upc * mirror)));
    // Rd = [G] [S]^T (his hand frame onto the controller's), td = wrist - Rd bo.
    handpal::Affine d;
    for (int r = 0; r < 3; ++r)
      for (int c = 0; c < 3; ++c) {
        double s = 0;
        for (int a = 0; a < 3; ++a) s += (&G[a].x)[r] * (&S[a].x)[c];
        d.m[r][c] = s;
      }
    d.t[0] = d.t[1] = d.t[2] = 0;
    const xrmath::Vec3 rb = handpal::Apply(d, bo);
    d.t[0] = wrist.x - rb.x, d.t[1] = wrist.y - rb.y, d.t[2] = wrist.z - rb.z;
    t.hand[k] = d;
    t.wrist[k] = wrist;  // 6s: the whole arm shrinks onto the moved wrist.
    for (int r = 0; r < 3; ++r)  // 7p: the two frames (basis vectors as columns).
      for (int c = 0; c < 3; ++c) t.target[k].m[r][c] = (&G[c].x)[r], t.bone[k].m[r][c] = (&S[c].x)[r];
    t.target[k].t[0] = wrist.x, t.target[k].t[1] = wrist.y, t.target[k].t[2] = wrist.z;
    t.bone[k].t[0] = bo.x, t.bone[k].t[1] = bo.y, t.bone[k].t[2] = bo.z;
    {  // 9b: each knuckle's place against his hand bone (fixed by his skeleton: the knuckle joints don't move on the palm),
       // for turning a finger sideways about its real knuckle. Looked up again every 2 s (it's a constant), not every tick.
      static DWORD at[2] = {0, 0};
      static uintptr_t forPawn[2] = {0, 0};
      static xrmath::Vec3 local[2][4];
      static bool have[2] = {false, false};
      if (forPawn[k] != pawn || GetTickCount() - at[k] > 2000) {
        forPawn[k] = pawn, at[k] = GetTickCount(), have[k] = true;
        for (int f = 0; f < 4 && have[k]; ++f) {
          xrmath::Vec3 o, fax[3];
          have[k] = BoneFrame(pawn, g_hands.bones[(k == 0 ? 11 : 15) + f], o, fax);
          const xrmath::Vec3 off = xrmath::Sub(o, bo);
          local[k][f] = {xrmath::Dot(off, S[0]), xrmath::Dot(off, S[1]), xrmath::Dot(off, S[2])};  // In his hand bone's frame (S).
        }
      }
      t.haveKnuckles[k] = have[k];
      for (int f = 0; f < 4; ++f) t.knuckleLocal[k][f] = local[k][f];
    }
    g_lockNow[k].grab = nullptr;
    if (anchored && anchorFrame && anchorGrab) g_lockNow[k] = {anchorGrab, anchorWorld, anchorOff};  // 8h: for the editor's capture.
    {  // 8h: lock-on hand poses.
      input::HandControls hc[2];
      xr::Controls(hc);
      const char* grab = anchored ? nullptr : LockGrab(k, hc[k].grip);
      if (grab && cfg->GetEnum("body.lock_mode", "anchor") == "anchor" && std::strcmp(grab, "guard") != 0 && std::strcmp(grab, "carry") != 0) grab = nullptr;
      if (grab) {
        const std::string key = std::string("body.lock_") + grab + (k == 0 ? "_l_" : "_r_");
        xrmath::Quat q{cfg->GetFloat(key + "qx", 0), cfg->GetFloat(key + "qy", 0), cfg->GetFloat(key + "qz", 0), cfg->GetFloat(key + "qw", 1)};
        const double n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
        q = n > 1e-6 ? xrmath::Quat{q.x / n, q.y / n, q.z / n, q.w / n} : xrmath::Quat{0, 0, 0, 1};
        handpal::Affine off;  // In his hand's frame: a turn, then a shift (cm -> world units).
        const xrmath::Vec3 cols[3] = {xrmath::Rotate(q, {1, 0, 0}), xrmath::Rotate(q, {0, 1, 0}), xrmath::Rotate(q, {0, 0, 1})};
        for (int r = 0; r < 3; ++r)
          for (int c = 0; c < 3; ++c) off.m[r][c] = (&cols[c].x)[r];
        off.t[0] = cfg->GetFloat(key + "x", 0) * upc, off.t[1] = cfg->GetFloat(key + "y", 0) * upc, off.t[2] = cfg->GetFloat(key + "z", 0) * upc;
        const handpal::Affine h = handpal::Mul(t.bone[k], handpal::Mul(off, handpal::Inverse(t.bone[k])));
        t.hand[k] = h;
        t.wrist[k] = handpal::Apply(h, bo);
        g_lockNow[k] = {grab, t.bone[k], off};
        static const char* logged[2] = {nullptr, nullptr};
        if (logged[k] != grab) logged[k] = grab, LOG_I("hands", "%s hand locked on: %s", k ? "right" : "left", grab);
        continue;  // Not pinned to the controller: the hand and its fingers as his animation has them, moved by the offset.
      }
    }
    t.frames[k] = true;
  }
  t.haveMap = camera::CurrentMapping(t.mapBase, t.mapYaw);  // 7y.
  {  // 7z: his fingers from recorded poses (not the game's animation), except round a magazine or the rifle's front.
    const bool own = cfg->GetBool("body.recorded_fingers", true);
    t.knuckleDeg = cfg->GetFloat("body.finger_curl_deg", 55), t.tipDeg = cfg->GetFloat("body.finger_tip_deg", 80);
    t.thumbDeg = cfg->GetFloat("body.finger_thumb_deg", 25), t.leftSign = cfg->GetFloat("body.finger_left_sign", 1);
    t.pinkySpreadDeg = cfg->GetFloat("body.pinky_spread_deg", 8);  // 8p.
    {  // 9b: each finger's length, read again only when the settings change.
      static unsigned gen = 0;
      static double len[4] = {1, 1, 1, 1};
      if (gen != mod::CfgGeneration()) {
        gen = mod::CfgGeneration();
        static const char* const kLen[4] = {"body.finger_length_thumb", "body.finger_length_index", "body.finger_length_middle",
                                            "body.finger_length_little"};
        for (int f = 0; f < 4; ++f) len[f] = std::clamp(cfg->GetFloat(kLen[f], 1.0), 0.5, 1.5);
      }
      for (int f = 0; f < 4; ++f) t.fingerLen[f] = len[f];
    }
    for (int k = 0; k < 2; ++k) {
      for (int f = 0; f < 4; ++f) t.curl[k][f] = g_curlNow[k][f];
      const weapons::HandJob j = weapons::JobOf(k);
      t.ownFingers[k] = own && j != weapons::kJobMag && j != weapons::kJobFront;
      // 8k (user: "I want to be able to freely adjust his finger joints"): the hand editor's joint bends for what this hand
      // holds - body.pose_<what>_<l|r>_<finger>_<knuckle|tip> (degrees; -999 = the grip decides).
      static const char* const kJobs[] = {"", "pistol", "rifle", "front", "mag", "knife"};
      static input::HandControls hc[2];
      if (k == 0) xr::Controls(hc);
      const char* what = LockGrab(k, hc[k].grip);
      if (!what && throwing::Holding(k)) what = "throw";
      if (!what && j > weapons::kJobNone && j < weapons::kJobCount) what = kJobs[j];
      // 9b (user: "I want to set his hand model in a level and you force that to be the hand in each level"): an empty
      // hand's joints set in the editor (body.pose_empty_*, the same on every level) are his resting hand; the grip
      // still closes it into a fist from there (jointBlend).
      t.jointBlend[k] = !what;
      if (!what) what = "empty";
      // 9b: what's set in the editor for what this hand holds - each finger's knuckle and tip bend (-999: the grip decides)
      // and its spread (user: "Let me spread the fingers for every object not just this"); for an empty hand also its fist
      // (user: "add a separate option so I can adjust the empty hand model with a closed fist or palm"). Read again only
      // when the settings or what the hand holds change (user: "make sure to optimize the code for performance": it was
      // 48 settings lookups a hand every tick).
      struct PoseCache {
        unsigned gen = 0;
        const char* what = nullptr;
        double joint[4][2], fist[4][2], spread[4], spreadFist[4], move[4][3], moveFist[4][3];
        bool anySet = false;
      };
      static PoseCache cache[2];
      PoseCache& pc = cache[k];
      if (pc.gen != mod::CfgGeneration() || pc.what != what) {
        pc.gen = mod::CfgGeneration(), pc.what = what, pc.anySet = false;
        const bool empty = std::strcmp(what, "empty") == 0;
        auto spreadKey = [&](const char* w, int f) {  // body.pose_<what>_<l|r>_<finger>_spread
          std::string key = PoseKey(w, k, f, 0);
          return key.replace(key.size() - 7, 7, "spread");
        };
        for (int f = 0; f < 4; ++f) {
          for (int jn = 0; jn < 2; ++jn) {
            const double v = cfg->GetFloat(PoseKey(what, k, f, jn), -999);
            pc.joint[f][jn] = v > -900 ? v : NAN;
            pc.anySet = pc.anySet || v > -900;
            const double fv = empty ? cfg->GetFloat(PoseKey("fist", k, f, jn), -999) : -999;
            pc.fist[f][jn] = fv > -900 ? fv : NAN;
          }
          pc.spread[f] = std::clamp(cfg->GetFloat(spreadKey(what, f), 0), -45.0, 45.0);
          pc.spreadFist[f] = empty ? std::clamp(cfg->GetFloat(spreadKey("fist", f), 0), -45.0, 45.0) : pc.spread[f];
          for (int i = 0; i < 3; ++i) {  // 9b: the whole finger moved (body.pose_<what>_<l|r>_<finger>_m<x|y|z>)
            static const char* const kAx[3] = {"mx", "my", "mz"};
            auto moveKey = [&](const char* w) { std::string key = PoseKey(w, k, f, 0); return key.replace(key.size() - 7, 7, kAx[i]); };
            pc.move[f][i] = std::clamp(cfg->GetFloat(moveKey(what), 0), -8.0, 8.0);
            pc.moveFist[f][i] = empty ? std::clamp(cfg->GetFloat(moveKey("fist"), 0), -8.0, 8.0) : pc.move[f][i];
          }
        }
      }
      for (int f = 0; f < 4; ++f) {
        for (int jn = 0; jn < 2; ++jn) t.jointDeg[k][f][jn] = pc.joint[f][jn], t.fistDeg[k][f][jn] = pc.fist[f][jn];
        t.spreadOpen[k][f] = pc.spread[f], t.spreadFist[k][f] = pc.spreadFist[f];
        for (int i = 0; i < 3; ++i) t.moveOpen[k][f][i] = pc.move[f][i], t.moveFist[k][f][i] = pc.moveFist[f][i];
      }
      const bool anySet = pc.anySet;
      if (anySet) t.ownFingers[k] = own;  // (Round a magazine or the front too, once set.)
      // 9b: on a ladder (none of its joints set in the editor), his own fingers as his ladder animation wraps them round the rung.
      else if (what && std::strcmp(what, "ladder") == 0 && g_anchor[k].on && !FixedFrame() && cfg->GetBool("body.ladder_sam_hands", true)) t.ownFingers[k] = false;
    }
    t.record = !weapons::GunInHand() && weapons::JobOf(0) == weapons::kJobNone && weapons::JobOf(1) == weapons::kJobNone &&
               g_controllerNow && comfort::LiveState(g_controllerNow) == "s_PlayerWalking";
    // 8p: his palm's offset from his hand bone isn't learned in the EEV, nor for a second after (he lowers it).
    static DWORD eevAt = 0;
    if (g_controllerNow && comfort::LiveState(g_controllerNow) == "s_EEV") eevAt = GetTickCount();
    // 9b: and only while he walks or stands (not climbing, grabbing or in a menu), from 3 s after the EEV (its lowering
    // animation outlasted the 1 s before); once learnt it's kept (body.palm_learn_frames still frames).
    t.learnK = (!eevAt || GetTickCount() - eevAt > 3000) && g_controllerNow && comfort::LiveState(g_controllerNow) == "s_PlayerWalking";
    t.palmLearnFrames = static_cast<unsigned>(std::clamp(cfg->GetFloat("body.palm_learn_frames", 600), 30.0, 100000.0));
    t.crouched = comfort::IsCrouched(pawn);  // 9h.
    const bool walking = g_controllerNow && comfort::LiveState(g_controllerNow) == "s_PlayerWalking";
    // 9b (user: "No more of this wishy washy hand model stuff"): his open hand is no longer re-learnt from his animation
    // as he walks (it changed level by level and over time); it's the one measured once, shaped by the editor's settings.
    const bool learnOpen = cfg->GetBool("body.learn_open_pose", false);
    for (int k = 0; k < 2; ++k)
      t.learnOpen[k] = t.learnK && walking && t.frames[k] && weapons::JobOf(k) == weapons::kJobNone && !throwing::Holding(k) &&
                       learnOpen;
  }
  handpal::Publish(t);
}

// --- 7m (user: "Yes, start that" - Sam's own fingers bending to grip). The capture (tools/samcap) showed his hands are
// modelled finger by finger, each section led by its own palette slot: his finger bones are skinned after all. His
// skeleton (dynamic-pc.umd) has per hand "B L/R Finger0", "Finger01" (thumb), "Finger1"/"Finger11" (index),
// "Finger2"/"Finger21" (middle), "Finger3"/"Finger31" (ring and little), each with a "Nub". The engine's own
// Actor.SetBoneRotation turns them; the game then skins the fingers itself, and the hand edit (above) carries them to
// the controller with the hand. Grip curls the middle, ring and little fingers, the trigger the index, the thumb
// follows the grip. Axis, angles and space are settings until the right ones are known (body.finger_*).
struct FingerFns {
  bool tried = false;
  uintptr_t fn = 0;
  int name = -1, turn = -1, space = -1, alpha = -1;
  uint16_t size = 0;
  int32_t bones[2][8] = {};  // [hand][thumb 0/01, index 1/11, middle 2/21, ring+little 3/31]
} g_finger;
float g_fingerLast[2][4] = {{-1, -1, -1, -1}, {-1, -1, -1, -1}};  // Curl last sent per hand and finger (thumb, index, middle, ring).

int ParamOffsetOf(uintptr_t fn, const char* name) {
  for (int i = 0, n = ue::ObjectCount(); i < n; ++i) {
    const uintptr_t o = ue::ObjectAt(i);
    if (o && ue::ObjOuter(o) == fn && ue::ObjName(o) == name) return ue::PropertyOffset(o);
  }
  return -1;
}

bool ResolveFingers() {
  if (!g_finger.tried) {
    g_finger.tried = true;
    g_finger.fn = ue::FindObject("SetBoneRotation", "Function", "Actor");
    if (g_finger.fn) {
      g_finger.name = ParamOffsetOf(g_finger.fn, "BoneName"), g_finger.turn = ParamOffsetOf(g_finger.fn, "BoneTurn");
      g_finger.space = ParamOffsetOf(g_finger.fn, "Space"), g_finger.alpha = ParamOffsetOf(g_finger.fn, "Alpha");
      g_finger.size = ue::Read<uint16_t>(g_finger.fn + 0x74);
    }
    const char* const names[8] = {"Finger0", "Finger01", "Finger1", "Finger11", "Finger2", "Finger21", "Finger3", "Finger31"};
    int found = 0;
    for (int k = 0; k < 2; ++k)
      for (int b = 0; b < 8; ++b) found += (g_finger.bones[k][b] = NameIndex((std::string("B ") + (k ? "R " : "L ") + names[b]).c_str())) >= 0;
    LOG_I("body", "fingers: SetBoneRotation %s (BoneName +%d, BoneTurn +%d, Space +%d, Alpha +%d, %u bytes), %d of 16 finger bones", g_finger.fn ? "ok" : "MISSING",
          g_finger.name, g_finger.turn, g_finger.space, g_finger.alpha, g_finger.size, found);
  }
  return g_finger.fn && g_finger.name >= 0 && g_finger.turn >= 0 && g_finger.size <= 64;
}

void TurnBone(uintptr_t pawn, int32_t bone, const int32_t rot[3], int space, float alpha) {
  if (bone < 0) return;
  alignas(8) uint8_t parms[64] = {};
  memcpy(parms + g_finger.name, &bone, 4);
  memcpy(parms + g_finger.turn, rot, 12);
  if (g_finger.space >= 0) memcpy(parms + g_finger.space, &space, 4);
  if (g_finger.alpha >= 0) memcpy(parms + g_finger.alpha, &alpha, 4);
  camera::CallFunction(pawn, g_finger.fn, parms);
}

// Each hand's fingers to the controller's grip and trigger (0 = open, 1 = closed), sent when they change.
int FingerAxisIndex() {
  const std::string axis = mod::Cfg()->GetEnum("body.finger_axis", "yaw");
  return axis == "pitch" ? 0 : axis == "yaw" ? 1 : 2;
}

// 7t (user: "the fingers look messed up when it's gripped. Doesn't look natural"; the clip: the index stood straight up
// out of the fist, the fingers folded flat into the palm like a mitten, the thumb stuck out sideways): the index now
// follows the grip part way (the trigger closes it the rest), each finger bends less at the knuckle than at its second
// joint (body.finger_curl_deg / finger_tip_deg), and the thumb has its own axis and angle (body.finger_thumb_axis /
// finger_thumb_deg) - its bones don't point the way the fingers' do. All live, with debug menu sliders.
void FingersTick(uintptr_t pawn) {
  auto cfg = mod::Cfg();
  if (g_hands.phase != 3) return;  // 7q: not while the fingers are being probed.
  if (!cfg->GetBool("body.sam_fingers", true) || !ResolveFingers()) return;
  auto axisOf = [](const std::string& s) { return s == "pitch" ? 0 : s == "yaw" ? 1 : 2; };
  const std::string axis = cfg->GetEnum("body.finger_axis", "yaw"), thumbAxis = cfg->GetEnum("body.finger_thumb_axis", "pitch");
  const int a = axisOf(axis), ta = axisOf(thumbAxis);
  const double knuckle = cfg->GetFloat("body.finger_curl_deg", 55), tip = cfg->GetFloat("body.finger_tip_deg", 80),
               thumbDeg = cfg->GetFloat("body.finger_thumb_deg", 25), indexRest = cfg->GetFloat("body.finger_index_with_grip", 0.6);
  const double units = 65536.0 / 360.0;
  const int space = static_cast<int>(cfg->GetFloat("body.finger_space", 0));
  const double leftSign = cfg->GetFloat("body.finger_left_sign", 1);
  static std::string lastKey;  // A new axis or angle (debug menu): every finger sent again.
  char key[96];
  snprintf(key, sizeof key, "%s %s %.1f %.1f %.1f %.2f %d %.0f", axis.c_str(), thumbAxis.c_str(), knuckle, tip, thumbDeg, indexRest, space, leftSign);
  if (lastKey != key)
    for (auto& h : g_fingerLast)
      for (float& v : h) v = -1;
  lastKey = key;
  input::HandControls hc[2];
  xr::Controls(hc);
  for (int k = 0; k < 2; ++k) {
    const input::HandControls& c = hc[k];
    float grip = std::clamp(c.grip, 0.f, 1.f);
    const float trigger = std::clamp(c.trigger, 0.f, 1.f);
    // 7z (user: "left hand index finger isn't like the right hand"): without a gun the index closes with the grip all
    // the way (it waited for the trigger, which only the gun hand pulls); holding a gun it rests along the frame.
    const bool gunHand = weapons::Held(k) != weapons::kNone;
    float index = std::max(trigger, static_cast<float>(grip * (gunHand ? indexRest : 1.0)));
    // 7v: the openness set for what the hand holds (gun, front grip, magazine, knife) in place of the grip.
    const float job = weapons::JobCurl(k);
    if (job >= 0) {
      const weapons::HandJob j = weapons::JobOf(k);
      grip = job;
      index = j == weapons::kJobPistol || j == weapons::kJobRifle ? std::max(trigger, static_cast<float>(job * indexRest)) : job;
    }
    float curl[4] = {grip, index, grip, grip};  // Thumb, index, middle, ring+little.
    for (int f = 0; f < 4; ++f) {  // 8h: a finger set by the hand tool for this job; a gun's index still follows the trigger.
      const float set = weapons::JobFinger(k, f);
      if (set >= 0) curl[f] = f == 1 && gunHand ? std::max(trigger, set) : set;
    }
    for (int f = 0; f < 4; ++f) g_curlNow[k][f] = curl[f];
    // 7z: fingers the mod draws itself (hand_palette) get no bend from the game's bones (it would come on top); a hand
    // round a magazine or the rifle's front keeps the game's cup with the bend.
    const weapons::HandJob job7z = weapons::JobOf(k);
    const bool drawnByMod = cfg->GetBool("body.recorded_fingers", true) && job7z != weapons::kJobMag && job7z != weapons::kJobFront;
    float sent[4];
    for (int f = 0; f < 4; ++f) sent[f] = drawnByMod ? 0.f : curl[f];
    const double sign = k == 0 ? leftSign : 1.0;
    for (int f = 0; f < 4; ++f) {
      if (std::fabs(sent[f] - g_fingerLast[k][f]) < 0.02f) continue;
      g_fingerLast[k][f] = sent[f];
      int32_t r1[3] = {0, 0, 0}, r2[3] = {0, 0, 0};
      if (f == 0) {
        r1[ta] = r2[ta] = static_cast<int32_t>(sent[f] * thumbDeg * units * sign);
      } else {
        r1[a] = static_cast<int32_t>(sent[f] * knuckle * units * sign);
        r2[a] = static_cast<int32_t>(sent[f] * tip * units * sign);
      }
      TurnBone(pawn, g_finger.bones[k][f * 2], r1, space, 1.f);      // The knuckle.
      TurnBone(pawn, g_finger.bones[k][f * 2 + 1], r2, space, 1.f);  // The second joint.
    }
  }
  static DWORD lastLog = 0;
  if (GetTickCount() - lastLog > 3000)
    lastLog = GetTickCount(), LOG_I("body", "fingers: L grip %.2f trigger %.2f | R grip %.2f trigger %.2f (%s %.0f/%.0f deg, thumb %s %.0f)", hc[0].grip,
                                    hc[0].trigger, hc[1].grip, hc[1].trigger, axis.c_str(), knuckle, tip, thumbAxis.c_str(), thumbDeg);
}

void FingersOff(uintptr_t pawn) {  // Back to the game's own pose.
  if (!pawn || !g_finger.fn || g_fingerLast[0][0] < 0) return;
  const int32_t zero[3] = {0, 0, 0};
  for (int k = 0; k < 2; ++k)
    for (int b = 0; b < 8; ++b) TurnBone(pawn, g_finger.bones[k][b], zero, 0, 0.f);
  for (auto& h : g_fingerLast)
    for (float& v : h) v = -1;
}

void HandsOff() {
  FingersOff(g_hands.pawn);
  if (!g_hands.pawn) return;
  ShowGear();
  handpal::Reset();
  if (g_hands.pawn && g_fn.setBoneScale)
    for (int i = 0; i < handpal::kProbeCount; ++i) Scale(g_hands.pawn, 0, g_hands.bones[i], 1.f);
  g_hands = Hands{};
}

}  // namespace

bool ShowingSam() { return g_showing; }
void RemeasureHands() { g_remeasure = true; }
bool LastHandBones(xrmath::Vec3 out[2]) {
  if (!g_showing || !g_haveBones) return false;
  out[0] = g_bones[0], out[1] = g_bones[1];
  return true;
}

bool HandBone(uintptr_t controller, int hand, xrmath::Vec3& world) {
  Resolve();
  if (!g_fn.boneCoords || g_fn.offPawn < 0) return false;
  const uintptr_t pawn = ue::Read<uintptr_t>(controller + g_fn.offPawn);
  const int32_t bone = hand == 0 ? g_fn.lHand : g_fn.rHand;
  return pawn && bone >= 0 && BoneOrigin(pawn, bone, world);
}

// 7z (user: "make sams off hand normal when the dominate one grabs a gun and only put it in that position when he's
// grabbing ammo since it looks natural for grabbing a clip"): with a gun out the game plays its two-handed aiming
// animation, which cups his other hand round the gun. While one hand holds a gun and the other holds nothing, that
// other hand plays the pose he has walking without a gun (the channel-0 sequence seen last then), blended in on its
// own channel for the hand bone and its fingers only (Actor.AnimBlendParams + LoopAnim); holding a magazine or the
// rifle's front, the game's cup stays. body.off_hand_own_pose.
struct AnimFns {
  bool tried = false;
  uintptr_t blend = 0, loop = 0, params = 0;
  int bStage = -1, bAlpha = -1, bIn = -1, bOut = -1, bBone = -1;
  int lSeq = -1, lRate = -1, lTween = -1, lChan = -1;
  int pChan = -1, pSeq = -1;
} g_anim;
int32_t g_neutralSeq = -1;  // Name index of his no-gun pose.
bool g_offPose[2] = {false, false};

void OffHandPoseTick(uintptr_t controller, uintptr_t pawn) {
  if (!g_anim.tried) {
    g_anim.tried = true;
    g_anim.blend = ue::FindObject("AnimBlendParams", "Function", "Actor");
    g_anim.loop = ue::FindObject("LoopAnim", "Function", "Actor");
    g_anim.params = ue::FindObject("GetAnimParams", "Function", "Actor");
    if (g_anim.blend)
      g_anim.bStage = ParamOffsetOf(g_anim.blend, "Stage"), g_anim.bAlpha = ParamOffsetOf(g_anim.blend, "BlendAlpha"),
      g_anim.bIn = ParamOffsetOf(g_anim.blend, "InTime"), g_anim.bOut = ParamOffsetOf(g_anim.blend, "OutTime"),
      g_anim.bBone = ParamOffsetOf(g_anim.blend, "BoneName");
    if (g_anim.loop)
      g_anim.lSeq = ParamOffsetOf(g_anim.loop, "Sequence"), g_anim.lRate = ParamOffsetOf(g_anim.loop, "Rate"),
      g_anim.lTween = ParamOffsetOf(g_anim.loop, "TweenTime"), g_anim.lChan = ParamOffsetOf(g_anim.loop, "Channel");
    if (g_anim.params) g_anim.pChan = ParamOffsetOf(g_anim.params, "Channel"), g_anim.pSeq = ParamOffsetOf(g_anim.params, "OutSeqName");
    LOG_I("body", "off-hand pose: AnimBlendParams %s (stage %d alpha %d bone %d), LoopAnim %s (seq %d chan %d), GetAnimParams %s (seq %d)",
          g_anim.blend ? "ok" : "MISSING", g_anim.bStage, g_anim.bAlpha, g_anim.bBone, g_anim.loop ? "ok" : "MISSING", g_anim.lSeq, g_anim.lChan,
          g_anim.params ? "ok" : "MISSING", g_anim.pSeq);
  }
  if (!g_anim.blend || !g_anim.loop || g_anim.bStage < 0 || g_anim.bAlpha < 0 || g_anim.bBone < 0 || g_anim.lSeq < 0 || g_anim.lChan < 0) return;
  // His no-gun pose: what channel 0 plays while he walks or stands with no gun out.
  if (!weapons::GunInHand() && g_anim.params && g_anim.pChan >= 0 && g_anim.pSeq >= 0 && comfort::LiveState(controller) == "s_PlayerWalking") {
    alignas(8) uint8_t parms[64] = {};
    if (camera::CallFunction(pawn, g_anim.params, parms)) {
      int32_t seq = 0;
      memcpy(&seq, parms + g_anim.pSeq, 4);
      if (seq > 0 && seq != g_neutralSeq) {
        g_neutralSeq = seq;
        static int logs = 0;
        if (logs++ < 6) LOG_I("body", "off-hand pose: his no-gun pose is %s", ue::NameOf(seq).c_str());
      }
    }
  }
  const bool enabled = mod::Cfg()->GetBool("body.off_hand_own_pose", false);
  for (int k = 0; k < 2; ++k) {
    const bool want = enabled && g_neutralSeq > 0 && weapons::GunInHand() && weapons::Held(k) == weapons::kNone && weapons::JobOf(k) == weapons::kJobNone;
    if (want == g_offPose[k]) continue;
    g_offPose[k] = want;
    const int channel = 12 + k;
    const int32_t bone = k == 0 ? g_fn.lHand : g_fn.rHand;
    alignas(8) uint8_t bp[64] = {};
    const float alpha = want ? 1.f : 0.f, blendTime = 0.15f;
    memcpy(bp + g_anim.bStage, &channel, 4), memcpy(bp + g_anim.bAlpha, &alpha, 4), memcpy(bp + g_anim.bBone, &bone, 4);
    if (g_anim.bIn >= 0) memcpy(bp + g_anim.bIn, &blendTime, 4);
    if (g_anim.bOut >= 0) memcpy(bp + g_anim.bOut, &blendTime, 4);
    camera::CallFunction(pawn, g_anim.blend, bp);
    if (want) {
      alignas(8) uint8_t lp[64] = {};
      const float rate = 1.f, tween = 0.15f;
      memcpy(lp + g_anim.lSeq, &g_neutralSeq, 4), memcpy(lp + g_anim.lChan, &channel, 4);
      if (g_anim.lRate >= 0) memcpy(lp + g_anim.lRate, &rate, 4);
      if (g_anim.lTween >= 0) memcpy(lp + g_anim.lTween, &tween, 4);
      camera::CallFunction(pawn, g_anim.loop, lp);
    }
    for (float& v : g_fingerLast[k]) v = -1;  // His fingers sent again over the new pose.
    LOG_I("body", "off-hand pose: %s hand %s", k == 0 ? "left" : "right", want ? "on its own no-gun pose" : "back to the game's");
  }
}

void OnPlayerTick(uintptr_t controller) {
  auto cfg = mod::Cfg();
  g_controllerNow = controller;
  Resolve();
  // 6h: his body is only shown after ~20 ticks in a level, so the draw hook's "what's new when he appears" comparison
  // is against frames of this level (not a loading screen, whose difference would be the whole level).
  static uintptr_t settlePawn = 0;
  static int settle = 0;
  const uintptr_t nowPawn = g_fn.offPawn >= 0 ? ue::Read<uintptr_t>(controller + g_fn.offPawn) : 0;
  // 8g: a new mission (the game's device made again) starts over too, even if his pawn is at the same address.
  static unsigned settleGen = 0;
  const unsigned gen = render::DeviceGeneration();
  // 8l: with his prints saved (an earlier level), he's shown a few ticks in and known by them; tried once a level - if
  // they don't match he's looked for the old way.
  static bool printTried = false;
  static bool printMissed = false;  // 8p: the prints missed this level: found the old way from then on (not missed again).
  // 9c (user: level 1's hands "entirely invisible", Hokkaido's "weirdly positioned"; the log: Hokkaido -> Lighthouse found
  // the new Sam at the old one's address and took it for an alt-tab - "as probed before the game's device was made again" -
  // so Hokkaido's measurements went onto level 1's outfit and were saved as its own): a new level is told by its
  // controller's name too (EPlayerController6, 7, ... - one per level load).
  static uintptr_t settleCtl = 0;
  static std::string settleCtlName;
  static uintptr_t outfitFor = 0;
  if (nowPawn != settlePawn || gen != settleGen || controller != settleCtl) {
    const std::string ctlName = ue::ObjPath(controller);
    const bool sameLevel = ctlName == settleCtlName;
    if ((gen != settleGen || !sameLevel) && g_hands.pawn) {  // His hands found again (probes) for this mission.
      // 8m: the same Sam with his hands ready (an alt-tab, not a new mission): what the probes learned is kept.
      const bool keep = sameLevel && nowPawn == settlePawn && g_hands.pawn == nowPawn && g_hands.phase == 3 && cfg->GetBool("body.keep_probes", true);
      if (keep) handpal::Keep(), LOG_I("hands", "the game's device was made again with the same Sam: his hand probes kept");
      else handpal::DropKept();
      g_keptPawn = keep ? nowPawn : 0;
      g_hands.pawn = 0;
    }
    settlePawn = nowPawn, settleGen = gen, settleCtl = controller, settleCtlName = ctlName, settle = 0;
    outfitFor = 0;
    printTried = false, printMissed = false;
    render::SetSamPrintMode(false);
  }
  // 9c: level 1's outfit put on him as soon as he's there - before he's shown and his draws are told apart.
  if (nowPawn && outfitFor != nowPawn) outfitFor = nowPawn, ForceOutfit(nowPawn);
  if (g_remeasure.exchange(false) && nowPawn) {  // 9c: VR SETTINGS - HANDS: this level's hands measured again.
    handpal::ForgetSaved(MeasureKey(nowPawn));
    handpal::DropKept();
    g_keptPawn = 0, g_hands.pawn = 0;  // (Set up afresh at the next HandsTick: nothing saved, so probed.)
  }
  // 8h: shown once the draw hook has seen enough gameplay frames without him (10) to tell his draws apart; and if it then
  // finds none of his (his body would show whole), hidden again and looked for afresh.
  const bool wanted = cfg->GetBool("body.sam_hands", false) && nowPawn;
  // 8j (user: on levels 2 and 3, and on level 1 loaded again, "the camera was pulled behind Sam": none of his draws were
  // found, or a wrong one, so his whole body showed in front of the view): once shown, he is told by his skeleton - his
  // root bone at half scale for a few ticks, and the skinned draws whose bones shrank are his (render::SamIdentify).
  static bool idDone = false;
  static int idStep = 0, idTicks = 0;
  // 8k (user: Sam's body still showing on level 2; the log: two of his draws didn't change at all with the pelvis halved -
  // their bones aren't under it): his main bones are all halved, each in its own scale slot (4 on), so every draw of his changes.
  static std::vector<int32_t> idBones;
  static bool idResolved = false;
  auto scaleAll = [&](uintptr_t p, float s) {
    for (size_t i = 0; i < idBones.size(); ++i) Scale(p, 4 + static_cast<int>(i), idBones[i], s);
  };
  static uintptr_t idPawn = 0;
  if (settle == 0 && idStep == 0) idDone = false;  // A new level, his pawn, or a retry: told afresh.
  if (render::SamFoundByPrint()) idDone = true;  // 8l: known by his prints - no skeleton test.
  // 8o (user: level 2 "still broke the model"; the log: his level-1 prints didn't match - another outfit - and the skeleton
  // test then ran with him already shown and no frames without him to compare, taking 10 wrong draws): a miss of his
  // prints hides him again and he's found as on a fresh level 1 (frames without him first, then shown); the prints of the
  // new outfit are learned then, so the next load of it knows him.
  // 8p (user: level 2 "still got the bug"; the log: this fired again every time he was shown afresh - before the old way
  // had found anything - so he was hidden and shown in a loop and never found): once a level.
  if (wanted && g_showing && printTried && !printMissed && idStep == 0 && !render::SamFoundByPrint() && render::SamDrawsFound() == 0) {
    printMissed = true;
    LOG_W("body", "Sam's saved prints didn't match (another outfit): hidden again to be found from the start");
    render::SetSamPrintMode(false);
    render::ForgetSam();
    HandsOff();
    g_showing = false, settle = 0, idDone = false;
    return;
  }
  if (wanted && g_showing && idStep == 0 && !idDone && render::SamDrawsFound() >= 0) {
    HandsOff();  // His hands found again (probes) once his draws are known.
    idStep = 1, idTicks = 0, idPawn = nowPawn;
  }
  if (idStep) {
    if (!wanted || !g_showing || nowPawn != idPawn) {
      if (idPawn && ue::IsLive(idPawn)) scaleAll(idPawn, 1.f);
      render::SetSamIdPhase(0);
      idStep = 0;
    } else {
      ++settle;
      if (++idTicks == 1) {
        if (!idResolved) {
          idResolved = true;
          std::string names;
          for (const char* name : {"B Pelvis", "B Spine", "B Spine1", "B Spine2", "B Neck", "B Head", "B L Clavicle", "B R Clavicle", "B L Thigh",
                                   "B R Thigh", "B CoatR", "B CoatL"}) {
            const int32_t b = NameIndex(name);
            xrmath::Vec3 o;
            if (b >= 0 && BoneOrigin(nowPawn, b, o)) idBones.push_back(b), names += names.empty() ? name : std::string(", ") + name;
          }
          if (idBones.empty()) LOG_W("body", "Sam told by his skeleton: none of his main bones found - newness only");
          else LOG_I("body", "Sam told by his skeleton: halving %s", names.c_str());
        }
        if (idBones.empty()) idStep = 0, idDone = true;
        else render::SetSamIdPhase(1);
      } else if (idTicks == 7) {
        scaleAll(nowPawn, 0.5f);
        render::SetSamIdPhase(0);
      } else if (idTicks == 10) {
        render::SetSamIdPhase(2);
      } else if (idTicks >= 16) {
        scaleAll(nowPawn, 1.f);
        const int found = render::SamIdentify();
        if (!found) LOG_W("body", "Sam told by his skeleton: no draw shrank (%d found by newness)", render::SamDrawsFound());
        idStep = 0, idDone = true;
      }
      if (idStep) return;  // His body stays shown whole for these few ticks.
    }
  }
  if (wanted && g_showing && (render::SamDrawsFound() == 0 || g_redetect)) {
    g_redetect = false;
    render::SetSamPrintMode(false);  // (The old way from here, for this level.)
    static int retries = 0;
    LOG_W("body", "none of Sam's draws were found: hidden again to look afresh (%d)", ++retries);
    render::ForgetSam();
    settle = 0;
    idDone = false;
  }
  const bool byPrint = !printTried && render::HaveSamPrints();
  const bool wasShowing = g_showing;
  // Shown by prints there's no baseline to wait for: kept shown until a retry hides him (settle 0).
  const bool keep = wasShowing && settle > 0 && printTried;
  // 9c (user: "make the hands load in faster"; the log: 9 ticks took 1.1-1.6 s while a level settles): known by his
  // prints he's shown body.print_show_ticks in (3, was 8 - level 1's outfit goes on at the first tick); a miss still
  // falls back to finding him the old way.
  static DWORD firstTickAt = 0;
  if (settle == 0) firstTickAt = GetTickCount();
  const int printTicks = std::clamp(static_cast<int>(cfg->GetFloat("body.print_show_ticks", 3)), 1, 30);
  g_showing = wanted && (keep || (byPrint ? ++settle > printTicks : ++settle > 20 && render::SamBaselineFrames() >= 10));
  if (g_showing && !wasShowing && byPrint) {
    printTried = true;
    render::SetSamPrintMode(true);
    LOG_I("body", "Sam shown %d ticks (%lu ms) in, to be known by his saved prints", settle, GetTickCount() - firstTickAt);
  }
  if (!g_showing) {
    HandsOff();
    return;
  }
  Resolve();
  if (!g_fn.setBoneScale || g_fn.offPawn < 0 || g_fn.head < 0) {
    g_showing = false;
    return;
  }
  const uintptr_t pawn = ue::Read<uintptr_t>(controller + g_fn.offPawn);
  if (!pawn) return;
  HandsTick(pawn);  // 6h: his real hands at the controllers, the rest of him hidden.
  OffHandPoseTick(controller, pawn);  // 7z.
  FingersTick(pawn);  // 7m: his own fingers curled by the grip and trigger.
  xrmath::Vec3 target[2] = {};
  for (int k = 0; k < 2; ++k)
    if (xr::Hand(k).grip.valid) camera::TrackingToWorld(xr::Hand(k).grip.position, target[k]);
  g_haveBones = BoneOrigin(pawn, g_fn.lHand, g_bones[0]) && BoneOrigin(pawn, g_fn.rHand, g_bones[1]);  // For the scan (5r).
  {  // 6f: with a body scan (diag.sam_scan changed), every bone of his in the world, to match the GPU bone palette.
    static double lastScan = -1;
    const double scan = cfg->GetFloat("diag.sam_scan", 0);
    if (lastScan >= 0 && scan != lastScan) {
      static std::vector<int32_t> bones;
      if (bones.empty())
        for (int i = 0, n = ue::NameCount(); i < n; ++i)
          if (ue::NameOf(i).rfind("B ", 0) == 0) bones.push_back(i);
      for (int32_t b : bones) {
        struct {
          int32_t bone;
          uint32_t forceRefresh;
          float c[12];
        } p{b, 1, {}};
        if (camera::CallFunction(pawn, g_fn.boneCoords, &p) && (p.c[0] != 0 || p.c[1] != 0))
          LOG_I("body", "bone %s: origin (%.2f %.2f %.2f) X (%.3f %.3f %.3f) Y (%.3f %.3f %.3f) Z (%.3f %.3f %.3f)", ue::NameOf(b).c_str(), p.c[0],
                p.c[1], p.c[2], p.c[3], p.c[4], p.c[5], p.c[6], p.c[7], p.c[8], p.c[9], p.c[10], p.c[11]);
      }
    }
    lastScan = scan;
  }
  static DWORD lastLog = 0;
  if (g_fn.boneCoords && GetTickCount() - lastLog > 2000) {
    lastLog = GetTickCount();
    xrmath::Vec3 lh{}, rh{};
    const bool okL = BoneOrigin(pawn, g_fn.lHand, lh), okR = BoneOrigin(pawn, g_fn.rHand, rh);
    LOG_I("body", "hands: L bone (%.0f, %.0f, %.0f) target (%.0f, %.0f, %.0f) | R bone (%.0f, %.0f, %.0f) target (%.0f, %.0f, %.0f)%s",
          lh.x, lh.y, lh.z, target[0].x, target[0].y, target[0].z, rh.x, rh.y, rh.z, target[1].x, target[1].y, target[1].z,
          okL && okR ? "" : " (bone read failed)");
  }
}

}  // namespace scctvr::body

namespace scctvr::body {
bool LockedOn(int hand, std::string& grab, handpal::Affine& bone, handpal::Affine& offset) {
  if (hand < 0 || hand > 1 || !g_lockNow[hand].grab) return false;
  grab = g_lockNow[hand].grab, bone = g_lockNow[hand].bone, offset = g_lockNow[hand].offset;
  return true;
}
}  // namespace scctvr::body

namespace scctvr::body {
namespace {
DWORD g_handAdjustEnded = 0;
void EndHandAdjust() { g_handAdjust.on = false, g_handAdjust.what[0] = g_handAdjust.what[1] = -1, g_handAdjustEnded = GetTickCount(); }
}
// 8n: every tick - each gun hand's offset into xr::Hand (live while it's being adjusted, so the hand and gun stay put),
// then the X button: held with a gun in hand, that hand (and gun) stays where it is; tapped, its offset is saved so it
// sits there from your controller as it is now. With nothing in either hand only if body.hand_adjust_empty (both hands).
void HandAdjustTick(bool adjustHeld, bool adjustTap) {
  const auto cfg = mod::Cfg();
  const int what[2] = {OffsetWhat(0), OffsetWhat(1)};
  if (g_handAdjust.on) {
    bool same = true;
    for (int k = 0; k < 2; ++k) same = same && (g_handAdjust.what[k] < 0 || what[k] == g_handAdjust.what[k]);
    if (!same || (g_handAdjust.what[0] == 0 && g_hands.phase != 3)) {
      EndHandAdjust();
      LOG_I("hands", "hand adjustment cancelled (%s)", same ? "his hands are gone" : "what a hand holds changed");
    }
  }
  for (int k = 0; k < 2; ++k) {
    const xr::HeadPose& raw = xr::RawHand(k).grip;
    if (g_handAdjust.on && g_handAdjust.what[k] > 0 && raw.valid) {
      const HandOffset o = Between(raw, g_handAdjust.frozen[k]);
      xr::SetHandOffset(k, true, o.q, o.t);
    } else if (what[k] > 0) {
      const HandOffset o = OffsetOf(what[k], k);
      xr::SetHandOffset(k, true, o.q, o.t);
    } else {
      xr::SetHandOffset(k, false);
    }
  }
  if (g_handAdjust.on) {
    if (!adjustTap) return;
    for (int k = 0; k < 2; ++k) {
      const xr::HeadPose& raw = xr::RawHand(k).grip;
      if (g_handAdjust.what[k] < 0 || !raw.valid || !g_handAdjust.frozen[k].valid) continue;
      const HandOffset o = Between(raw, g_handAdjust.frozen[k]);
      SaveOffset(g_handAdjust.what[k], k, o);
      xr::Pulse(k, 0.8f, 0.12f);
      LOG_I("hands", "hand adjustment saved for the %s hand (%s): (%.1f, %.1f, %.1f) cm", k ? "right" : "left",
            g_handAdjust.what[k] ? kOffsetWhat[g_handAdjust.what[k]] : "empty", o.t.x * 100, o.t.y * 100, o.t.z * 100);
    }
    EndHandAdjust();
    return;
  }
  if (!adjustHeld || !cfg->GetBool("body.hand_adjust", true)) return;
  const bool gun = what[0] > 0 || what[1] > 0;
  const bool empty = !gun && what[0] == 0 && what[1] == 0 && g_hands.phase == 3 && cfg->GetBool("body.hand_adjust_empty", false);
  if (!gun && !empty) return;
  bool any = false;
  for (int k = 0; k < 2; ++k) {
    g_handAdjust.what[k] = gun ? (what[k] > 0 ? what[k] : -1) : 0;
    g_handAdjust.frozen[k] = xr::HeadPose{};
    if (g_handAdjust.what[k] < 0 || !xr::RawHand(k).grip.valid) continue;
    // As shown now: a gun hand with its offset (xr::Hand), an empty one with its own.
    g_handAdjust.frozen[k] = gun ? xr::Hand(k).grip : Offset(xr::RawHand(k).grip, OffsetOf(0, k));
    any = true, xr::Pulse(k, 0.5f, 0.3f);
  }
  g_handAdjust.on = any;
  if (any)
    LOG_I("hands", "hand adjustment (%s): held still - move your hand%s to where it should be, then tap X to save",
          gun ? "gun hand" : "empty hands", gun ? "" : "s");
}
bool HandAdjusting() { return g_handAdjust.on || GetTickCount() - g_handAdjustEnded < 400; }

// 8m (user: "give me an option to duplicate the position of one of the hands onto the other and save it"): one hand's
// offsets (empty, pistol, SC-20K) onto the other, mirrored left-right (the grip's x axis).
void CopyHandOffset(int from) {
  if (from < 0 || from > 1) return;
  for (int what = 0; what < 3; ++what) {
    HandOffset o = OffsetOf(what, from);
    o.t.x = -o.t.x;
    o.q = {o.q.x, -o.q.y, -o.q.z, o.q.w};
    SaveOffset(what, 1 - from, o);
  }
  LOG_I("hands", "the %s hand's offsets copied onto the %s hand (mirrored)", from ? "right" : "left", from ? "left" : "right");
}
}  // namespace scctvr::body
