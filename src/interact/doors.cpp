#include "interact/doors.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "comfort/comfort.h"
#include "core/mod.h"
#include "core/ticks.h"
#include "core/ue_reflect.h"
#include "core/xr_math.h"
#include "diagnostics/log.h"
#include "gestures/gestures.h"
#include "input/action_map.h"
#include "input/xr_session.h"
#include "ui/action_wheel.h"

namespace scctvr::camera {
bool CallFunction(uintptr_t object, uintptr_t function, void* parms);
bool TrackingToWorld(const xrmath::Vec3& xrPos, xrmath::Vec3& world);
}

namespace scctvr::doors {
namespace {

// Recon (PLAYTEST-5c, memprobe): EDoorInteraction.Owner = the knob (EKnob : EDoorOpener), knob.Owner =
// the door (ESwingingDoor : EBaseDoor). The door turns towards TargetRotation over MoveTime, its handle
// moving with it (the engine moves attached actors). Opening is a Trigger event from Sam (the resting
// state s_Interpolating has its own Trigger; DoOpen called directly did nothing); a Trigger on an open
// door only re-opens it, so closing uses the door's DoClose (then Close).
struct Offsets {
  int owner = -1, rotation = -1, location = -1, closed = -1, opened = -1, target = -1, iManager = -1, interactions = -1,
      selected = -1, pawn = -1, status = -1, locked = -1, moveTime = -1;  // eLocked: eDoorSide, 0 = unlocked both sides.
  uintptr_t triggerClass = 0;        // EGameplayObject.Trigger (the door's class-level handler).
  uintptr_t doClose = 0, close = 0;  // EBaseDoor.DoClose / Close (no parameters).
  bool ok = false;
} g_off;
bool g_resolved = false;

bool Resolve() {
  if (g_resolved) return g_off.ok;
  g_resolved = true;
  g_off.owner = ue::OffsetOf("Actor", "Owner");
  g_off.rotation = ue::OffsetOf("Actor", "Rotation");
  g_off.location = ue::OffsetOf("Actor", "Location");
  g_off.closed = ue::OffsetOf("EBaseDoor", "ClosedRotation");
  g_off.target = ue::OffsetOf("EBaseDoor", "TargetRotation");
  g_off.opened = ue::OffsetOf("EBaseDoor", "OpenedRotation");
  g_off.iManager = ue::OffsetOf("PlayerController", "IManager");
  g_off.interactions = ue::OffsetOf("EInteractionManager", "Interactions");
  g_off.selected = ue::OffsetOf("EInteractionManager", "SelectedInteractions");
  g_off.pawn = ue::OffsetOf("Controller", "Pawn");
  g_off.status = ue::OffsetOf("EBaseDoor", "eStatus");
  g_off.locked = ue::OffsetOf("EBaseDoor", "eLocked");
  g_off.moveTime = ue::OffsetOf("EBaseDoor", "MoveTime");
  g_off.triggerClass = ue::FindObject("Trigger", "Function", "EGameplayObject");
  g_off.doClose = ue::FindObject("DoClose", "Function", "EBaseDoor");
  g_off.close = ue::FindObject("Close", "Function", "EBaseDoor");
  g_off.ok = g_off.owner >= 0 && g_off.rotation >= 0 && g_off.closed >= 0 && g_off.iManager >= 0 && g_off.interactions >= 0 &&
             g_off.selected >= 0 && g_off.pawn >= 0 && g_off.triggerClass && g_off.doClose;
  LOG_I("door", "door control %s", g_off.ok ? "ready" : "UNAVAILABLE (doors use the game's interaction)");
  return g_off.ok;
}

// Locked on either side (EBaseDoor.eLocked: eDoorSide, 0 = unlocked).
// 9b (user: stealth opening "opened a locked door ... which also got rid of the pick locking mini game"; the log:
// "EBaseDoor.eLocked not found"): with the lock unreadable every door read as unlocked. Now looked for again every 2 s,
// and until it's found every door counts as locked - the game's own interaction (its lockpick) for all of them.
bool Locked(uintptr_t door) {
  if (g_off.locked < 0) {
    static DWORD lastTry = 0;
    static bool told = false;
    const DWORD now = GetTickCount();
    if (now - lastTry > 2000) {
      lastTry = now;
      g_off.locked = ue::OffsetOf("EBaseDoor", "eLocked");
      if (g_off.status < 0) g_off.status = ue::OffsetOf("EBaseDoor", "eStatus");
    }
    if (g_off.locked < 0) {
      if (!told) told = true, LOG_W("door", "can't tell which doors are locked yet: all left to the game's own interaction");
      return true;
    }
    LOG_I("door", "door locks readable (EBaseDoor.eLocked @+0x%X)", g_off.locked);
  }
  return ue::Read<uint8_t>(door + g_off.locked) != 0;
}

// The door behind a door interaction (interaction -> knob -> door), or 0.
uintptr_t DoorOf(uintptr_t interaction) {
  if (!interaction || ue::ObjName(ue::ObjClass(interaction)) != "EDoorInteraction") return 0;
  const uintptr_t knob = ue::Read<uintptr_t>(interaction + g_off.owner);
  const uintptr_t door = knob ? ue::Read<uintptr_t>(knob + g_off.owner) : 0;
  return door && ue::ObjName(ue::ObjClass(door)).find("Door") != std::string::npos ? door : 0;
}

// The interaction the game would use now: IManager.Interactions[SelectedInteractions], or the first one
// (the index is -1 unless the interaction menu is open).
uintptr_t CurrentInteraction(uintptr_t controller) {
  const uintptr_t mgr = ue::Read<uintptr_t>(controller + g_off.iManager);
  if (!mgr) return 0;
  const uintptr_t data = ue::Read<uintptr_t>(mgr + g_off.interactions);
  const int32_t num = ue::Read<int32_t>(mgr + g_off.interactions + 4), sel = ue::Read<int32_t>(mgr + g_off.selected);
  if (!data || num <= 0 || num > 64) return 0;
  return ue::Read<uintptr_t>(data + (sel >= 0 && sel < num ? sel : 0) * 4);
}

// True if the game offers this door's interaction now (it's in the IManager list).
bool Offered(uintptr_t controller, uintptr_t door) {
  const uintptr_t mgr = ue::Read<uintptr_t>(controller + g_off.iManager);
  const uintptr_t data = mgr ? ue::Read<uintptr_t>(mgr + g_off.interactions) : 0;
  const int32_t num = mgr ? ue::Read<int32_t>(mgr + g_off.interactions + 4) : 0;
  for (int i = 0; data && i < num && i < 64; ++i)
    if (DoorOf(ue::Read<uintptr_t>(data + i * 4)) == door) return true;
  return false;
}

// Every door interaction of the level, found once per level (a full object scan; doors aren't spawned).
std::vector<uintptr_t> g_doorInteractions;
uintptr_t g_scannedFor = 0;
void ScanDoors(uintptr_t controller) {
  const bool stale = !g_doorInteractions.empty() && ue::ObjName(ue::ObjClass(g_doorInteractions[0])) != "EDoorInteraction";
  if (g_scannedFor == controller && !stale) return;
  g_scannedFor = controller;
  g_doorInteractions.clear();
  if (const uintptr_t cls = ue::FindObject("EDoorInteraction", "Class"))
    for (uintptr_t obj : ue::FindInstancesOf(cls, 1024))
      if (DoorOf(obj)) g_doorInteractions.push_back(obj);
  LOG_I("door", "%zu door handles in this level", g_doorInteractions.size());
}

// 9f (user's clip: "someone opening a door really hard on me and my vision bugs out and I'm not able to recover"; the
// log: a grip let go at an open door closed it - the game's DoClose didn't move it (Sam was in its way), so the retry's
// Close swung it through him and Sam stood inside the door, stuck). A door's slab in the floor plane: from its hinge
// (the door's Location) through its handle and 15% past it (as the door bash measured it).
struct Slab {
  double hx = 0, hy = 0, ex = 0, ey = 0, kz = 0;  // Hinge, hinge -> slab end, the handle's height.
};
bool SlabOf(uintptr_t interaction, uintptr_t door, Slab& s) {
  const uintptr_t knob = ue::Read<uintptr_t>(interaction + g_off.owner);
  if (!knob || g_off.location < 0) return false;
  s.hx = ue::Read<float>(door + g_off.location), s.hy = ue::Read<float>(door + g_off.location + 4);
  s.ex = (ue::Read<float>(knob + g_off.location) - s.hx) * 1.15, s.ey = (ue::Read<float>(knob + g_off.location + 4) - s.hy) * 1.15;
  s.kz = ue::Read<float>(knob + g_off.location + 8);
  return s.ex * s.ex + s.ey * s.ey >= 1;
}
// Floor-plane distance from (x, y) to the slab; (nx, ny) the unit direction from the slab's nearest point to (x, y).
double ToSlab(const Slab& s, double x, double y, double& nx, double& ny) {
  const double len2 = s.ex * s.ex + s.ey * s.ey;
  const double t = std::clamp(((x - s.hx) * s.ex + (y - s.hy) * s.ey) / len2, 0.0, 1.0);
  const double dx = x - (s.hx + s.ex * t), dy = y - (s.hy + s.ey * t), d = std::hypot(dx, dy);
  if (d > 1e-3) {
    nx = dx / d, ny = dy / d;
  } else {  // On the slab's line: one side first (the other is tried too).
    const double l = std::sqrt(len2);
    nx = -s.ey / l, ny = s.ex / l;
  }
  return d;
}
double SamRadius(uintptr_t pawn) {
  static const int off = ue::OffsetOf("Actor", "CollisionRadius");
  const double r = off >= 0 ? ue::Read<float>(pawn + off) : 0.0;
  return r > 5 && r < 200 ? r : 35.0;
}

// True if Sam stands where the door swings: within its reach of the hinge (plus his radius), at its height.
bool SamInSwing(uintptr_t controller, uintptr_t door) {
  const uintptr_t pawn = ue::Read<uintptr_t>(controller + g_off.pawn);
  if (!pawn || g_off.location < 0) return false;
  ScanDoors(controller);
  const double px = ue::Read<float>(pawn + g_off.location), py = ue::Read<float>(pawn + g_off.location + 4),
               pz = ue::Read<float>(pawn + g_off.location + 8), r = SamRadius(pawn);
  for (uintptr_t i : g_doorInteractions) {
    Slab s;
    if (DoorOf(i) != door || !SlabOf(i, door, s) || std::fabs(pz - s.kz) > 110) continue;
    if (std::hypot(px - s.hx, py - s.hy) < std::hypot(s.ex, s.ey) + r) return true;
  }
  return false;
}

// 9f: Sam inside a door - his centre nearer its slab than 60% of his radius, which his collision can't reach unless
// something swung the door through him - for half a second, the door still and Sam walking: put just clear of the slab
// on the side he's on, by the engine's SetLocation (which refuses a blocked spot; then the other side is tried). Never
// a write to his Location (the collision hash: exe+0x1E566C).
void FreeSamFromDoor(uintptr_t controller) {
  static DWORD nextCheck = 0, insideSince = 0;
  const DWORD now = GetTickCount();
  if (ticks::Before(nextCheck, now)) return;
  nextCheck = ticks::In(250);
  const uintptr_t pawn = ue::Read<uintptr_t>(controller + g_off.pawn);
  if (!pawn || g_off.location < 0 || g_off.target < 0 || !mod::Cfg()->GetBool("comfort.free_from_doors", true) ||
      comfort::LiveState(controller) != "s_PlayerWalking") {
    insideSince = 0;
    return;
  }
  ScanDoors(controller);
  const double px = ue::Read<float>(pawn + g_off.location), py = ue::Read<float>(pawn + g_off.location + 4),
               pz = ue::Read<float>(pawn + g_off.location + 8), r = SamRadius(pawn);
  uintptr_t door = 0;
  double best = r * 0.6, nx = 0, ny = 0;
  for (uintptr_t i : g_doorInteractions) {
    const uintptr_t d = DoorOf(i);
    Slab s;
    if (!d || !SlabOf(i, d, s) || std::fabs(pz - s.kz) > 110) continue;
    if (std::hypot(px - s.hx, py - s.hy) > std::hypot(s.ex, s.ey) + r) continue;  // Cheap: out of its reach.
    if (ue::Read<int32_t>(d + g_off.rotation + 4) != ue::Read<int32_t>(d + g_off.target + 4)) continue;  // Still swinging.
    double ux, uy;
    const double dist = ToSlab(s, px, py, ux, uy);
    if (dist < best) best = dist, door = d, nx = ux, ny = uy;
  }
  if (!door) {
    insideSince = 0;
    return;
  }
  if (!insideSince) {
    insideSince = now;
    return;
  }
  if (now - insideSince < 500) return;
  insideSince = 0;
  static const uintptr_t setLocation = ue::FindObject("SetLocation", "Function", "Actor");
  if (!setLocation) return;
  const double qx = px - nx * best, qy = py - ny * best, out = r + 6;  // The slab's nearest point, then clear of it.
  for (const double side : {1.0, -1.0}) {
    alignas(8) uint8_t parms[32] = {};
    const float to[3] = {static_cast<float>(qx + nx * out * side), static_cast<float>(qy + ny * out * side), static_cast<float>(pz)};
    memcpy(parms, to, sizeof to);
    if (camera::CallFunction(pawn, setLocation, parms) && (ue::Read<uint32_t>(reinterpret_cast<uintptr_t>(parms) + 12) & 1)) {
      LOG_I("door", "Sam was inside %s (%.0f units from its slab): moved %.0f units out, %s side", ue::ObjName(door).c_str(), best,
            out - best * side, side > 0 ? "his" : "the other");
      return;
    }
  }
  LOG_W("door", "Sam is inside %s (%.0f units from its slab) and neither side of it is free", ue::ObjName(door).c_str(), best);
}

uintptr_t TriggerFor(uintptr_t door) {
  static std::map<uintptr_t, uintptr_t> cache;  // UState -> its Trigger (or the class-level one)
  const uintptr_t state = ue::Read<uintptr_t>(ue::Read<uintptr_t>(door + 0xC) + 0x1C);  // StateFrame -> StateNode
  auto it = cache.find(state);
  if (it != cache.end()) return it->second;
  const uintptr_t fn = state ? ue::FindObject("Trigger", "Function", ue::ObjName(state)) : 0;
  LOG_I("door", "door state %s: Trigger %s", ue::ObjName(state).c_str(), fn ? "of the state" : "of the class");
  return cache[state] = fn ? fn : g_off.triggerClass;
}

struct BashRestore {  // A bashed door's own swing time, put back after the fast swing (5p).
  uintptr_t door = 0;
  float moveTime = 1.f;
  DWORD at = 0;
} g_bashRestore;
// 7h (user: "door bashing by punching a door. Ensure that when that happens it triggers the same door bash code that
// the actual game does"): the free bash (no Sam animation) now also does what the game's own bash does to the world:
// EBaseDoor.beeingBashed is set while it swings (what the door checks when it hits someone), its BashSound plays, and
// EPlayerController.NotifyDoorBashNoise (the bash's noise to the guards, from the game's bash animation) is called.
// `start` false: the swing is over, beeingBashed cleared.
void GameBash(uintptr_t controller, uintptr_t door, bool start) {
  static bool tried = false;
  static int bashedWord = -1, bashSound = -1;
  static uint32_t bashedMask = 0;
  static uintptr_t noise = 0, playSound = 0;
  if (!tried) {
    tried = true;
    if (const uintptr_t prop = ue::FindProperty("EBaseDoor", "beeingBashed")) {
      bashedWord = ue::PropertyOffset(prop);
      bashedMask = ue::Read<uint32_t>(prop + ue::GetLayout().propOffset + 0x10);
    }
    bashSound = ue::OffsetOf("EBaseDoor", "BashSound");
    noise = ue::FindObject("NotifyDoorBashNoise", "Function", "EPlayerController");
    playSound = ue::FindObject("PlaySound", "Function", "Actor");
    LOG_I("door", "game bash: beeingBashed %s, BashSound +0x%X, NotifyDoorBashNoise %s (%u parameters), PlaySound %s",
          bashedWord >= 0 && bashedMask ? "ok" : "MISSING", bashSound, noise ? "ok" : "MISSING", noise ? ue::Read<uint8_t>(noise + 0x73) : 0u,
          playSound ? "ok" : "MISSING");
  }
  if (!ue::IsLive(door)) return;
  if (bashedWord >= 0 && bashedMask) {
    uint32_t* w = reinterpret_cast<uint32_t*>(door + bashedWord);
    *w = start ? (*w | bashedMask) : (*w & ~bashedMask);
  }
  if (!start) return;
  const uintptr_t snd = bashSound >= 0 ? ue::Read<uintptr_t>(door + bashSound) : 0;
  if (snd && playSound) {
    struct {
      uintptr_t sound;
      uint32_t slot;
      float fade;
      uint32_t fadeType;
      float db;
      uint32_t mask, lipSynch, ret;
    } p{snd, 0, 0.f, 0, 0.f, 0, 0, 0};
    camera::CallFunction(door, playSound, &p);
  }
  // Only without parameters (the count is logged above): a call with unknown ones isn't made.
  if (noise && ue::Read<uint8_t>(noise + 0x73) == 0) camera::CallFunction(controller, noise, nullptr);
  LOG_I("door", "%s: the game's bash effects (bashed flag, %s, noise %s)", ue::ObjName(door).c_str(), snd ? ue::ObjName(snd).c_str() : "no bash sound",
        noise && ue::Read<uint8_t>(noise + 0x73) == 0 ? "sent" : "not sent");
}

uintptr_t g_closeRetry = 0;  // A door we asked to close: if DoClose didn't start it, try Close.
DWORD g_closeRetryAt = 0;

// A click: the door opens or closes by itself; Sam stays put.
void Swing(uintptr_t controller, uintptr_t door) {
  const bool open = IsOpenYaw(ue::Read<int32_t>(door + g_off.rotation + 4), ue::Read<int32_t>(door + g_off.closed + 4));
  if (open) {
    camera::CallFunction(door, g_off.doClose, nullptr);
    g_closeRetry = door;
    g_closeRetryAt = GetTickCount() + 400;
  } else {
    struct {
      uintptr_t other, instigator;
      int32_t eventId;  // FName None
      uint8_t pad[16];
    } parms{ue::Read<uintptr_t>(controller + g_off.pawn), ue::Read<uintptr_t>(controller + g_off.pawn), 0, {}};
    camera::CallFunction(door, TriggerFor(door), &parms);
  }
  LOG_I("door", "%s %s (Sam stays put): yaw %d, status %u", ue::ObjName(door).c_str(), open ? "closes (DoClose)" : "opens (Trigger)",
        ue::Read<int32_t>(door + g_off.rotation + 4), g_off.status >= 0 ? ue::Read<uint8_t>(door + g_off.status) : 255u);
}

// --- Stealth (user: "activate the open door stealth option if I hold grip. Let me move the door back and
// forth like Sam can"). The game's own s_OpenDoorStealth is chosen in its interaction menu: the user's
// input (hold Interaction, wheel one notch down, release) is replayed, then the hand's push/pull along
// the view drives the door like the stick/forward key does in that state.
void SendKey(WORD vk, bool down) {
  INPUT in{};
  in.type = INPUT_KEYBOARD;
  in.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
  in.ki.dwFlags = KEYEVENTF_SCANCODE | (down ? 0 : KEYEVENTF_KEYUP);
  SendInput(1, &in, sizeof(in));
}
void SendWheel(int notches) {
  INPUT in{};
  in.type = INPUT_MOUSE;
  in.mi.dwFlags = MOUSEEVENTF_WHEEL;
  in.mi.mouseData = static_cast<DWORD>(notches * WHEEL_DELTA);
  SendInput(1, &in, sizeof(in));
}

enum class Phase { None, Pending, MenuOpen, MenuPicked, Stealth };
struct Hold {
  Phase phase = Phase::None;
  int hand = -1;            // Grip hand driving it, or -1 for the interact button.
  uintptr_t door = 0;
  DWORD since = 0;
  bool haveAxis = false;        // 9b: the arm drives the door: pushing along `axis` (where you faced) opens it.
  xrmath::Vec3 axis{0, 0, -1};
  xrmath::Vec3 lastPos{}, startPos{};
  std::chrono::steady_clock::time_point lastAt{};
  double vel = 0;               // The arm's speed along `axis`, smoothed (m/s).
  bool bash = false;            // A door bash (PLAYTEST-5n): the menu's bash entry, then done.
  int notchesSent = 0;          // Menu wheel notches sent so far.
  int want = -1;                // 9d: notches to the chosen row (-1: stealth 1 / input.door_bash_notches).
  bool rowChecked = false;      // 9d: the row looked up in the game's built menu once it's up.
} g_hold;
float g_drive = 0;          // aForward for the door in stealth, this tick.
bool g_buttonConsumed = false;

void StartStealthMacro(bool bash = false, int row = -1) {
  SendKey(VK_SPACE, true);  // Hold Interaction: the game's interaction menu opens.
  g_hold.phase = Phase::MenuOpen;
  g_hold.bash = bash;
  g_hold.want = row, g_hold.rowChecked = false;
  g_hold.since = GetTickCount();
  LOG_I("door", "%s: %s option (hold Interaction, wheel down, release)", ue::ObjName(g_hold.door).c_str(), bash ? "bash" : "stealth");
}

void TickMacro(uintptr_t controller, bool gripHeld) {
  const DWORD t = GetTickCount() - g_hold.since;
  switch (g_hold.phase) {
    case Phase::MenuOpen:
      if (t >= 250) {  // 8p: 250 ms for the menu to open (was 350)
        // One notch down (towards the player): the stealth entry (user, 2026-10-29); the bash entry is further down
        // (input.door_bash_notches, 2: a guess until confirmed in the game's menu). PLAYTEST-5o: one double-size
        // wheel event counted as one step (the bash chose stealth), so each notch is its own event, 150 ms apart.
        if (g_hold.want < 0) g_hold.want = g_hold.bash ? static_cast<int>(mod::Cfg()->GetFloat("input.door_bash_notches", 2)) : 1;
        if (!g_hold.rowChecked) {  // 9d: the row the game's built menu gives it, when that list can be read.
          g_hold.rowChecked = true;
          const int row = actionwheel::GameMenuRow(controller, g_hold.bash ? actionwheel::kActBash : actionwheel::kActStealth);
          if (row >= 0 && row != g_hold.want) {
            LOG_I("door", "%s is row %d in the game's menu (expected %d)", g_hold.bash ? "bash" : "stealth", row + 1, g_hold.want + 1);
            g_hold.want = row;
          }
        }
        const int want = g_hold.want;
        if (g_hold.notchesSent < want && t >= 250u + 150u * static_cast<DWORD>(g_hold.notchesSent)) {
          SendWheel(-1);
          ++g_hold.notchesSent;
        }
        if (g_hold.notchesSent >= want) {
          g_hold.phase = Phase::MenuPicked;
          g_hold.since = GetTickCount();
        }
      }
      break;
    case Phase::MenuPicked:
      if (t >= 150) {  // 8p: was 250
        SendKey(VK_SPACE, false);  // Release: the chosen option runs.
        if (g_hold.bash) {  // The bash plays by itself.
          LOG_I("door", "door bash chosen");
          g_hold = {};
          break;
        }
        g_hold.phase = Phase::Stealth;
        g_hold.since = GetTickCount();
      }
      break;
    case Phase::Stealth: {
      const bool inStealth = comfort::LiveState(controller) == "s_OpenDoorStealth";
      if (!inStealth && t > 2500) {  // Never entered, or the game left it (opened/closed fully, or exited).
        LOG_I("door", "stealth door %s", t > 2600 ? "ended" : "didn't start");
        g_hold = {};
        break;
      }
      if (!inStealth || g_hold.hand < 0 || !gripHeld) break;  // The button version: the stick drives as usual.
      const xr::HeadPose& h = xr::Hand(g_hold.hand).grip;
      const xr::HeadPose& head = xr::Head();
      if (!h.valid || !head.valid) break;
      // 9b (user: the stealth door "is having a real hard time tracking my hand, make it open and close as I push my arm
      // along it or pull it back"; the log: "wants 20% open, is 0%" then "opens with the other input direction" back and
      // forth, the door pulled shut and the stealth over in 1-3 s). The hand's angle round the hinge was turned into a
      // wanted openness, and the input direction guessed from the door's turning - which read 0% and flipped it. In the
      // game's stealth door the forward input pushes the door open and back pulls it shut, from either side (the stick
      // works so). So now the arm is that input: its speed along where you faced when you took the handle (pushing
      // away + , pulling back -), smoothed, past a small dead zone, full input at input.door_push_full_mps. A still
      // arm holds the door where it is.
      const auto now = std::chrono::steady_clock::now();
      if (!g_hold.haveAxis) {
        xrmath::Vec3 f = xrmath::Rotate(head.orientation, {0, 0, -1});
        f.y = 0;
        const double len = std::hypot(f.x, f.z);
        g_hold.axis = len > 0.2 ? xrmath::Vec3{f.x / len, 0, f.z / len} : xrmath::Vec3{0, 0, -1};
        g_hold.lastPos = g_hold.startPos = h.position, g_hold.lastAt = now, g_hold.vel = 0, g_hold.haveAxis = true;
        break;
      }
      const double dt = std::chrono::duration<double>(now - g_hold.lastAt).count();
      if (dt < 0.002) break;
      const xrmath::Vec3 d{h.position.x - g_hold.lastPos.x, 0, h.position.z - g_hold.lastPos.z};
      g_hold.lastPos = h.position, g_hold.lastAt = now;
      const double v = std::clamp((d.x * g_hold.axis.x + d.z * g_hold.axis.z) / std::min(dt, 0.1), -3.0, 3.0);  // m/s.
      g_hold.vel += (v - g_hold.vel) * std::min(1.0, dt / 0.05);
      const auto cfg = mod::Cfg();
      const double dead = cfg->GetFloat("input.door_push_deadzone_mps", 0.04f);
      const double full = std::max(dead + 0.05, double(cfg->GetFloat("input.door_push_full_mps", 0.3f)));
      const double a = std::fabs(g_hold.vel);
      g_drive = a < dead ? 0.f : static_cast<float>(std::copysign(std::min(1.0, (a - dead) / (full - dead)), g_hold.vel));
      // 9b (user: "the stealth door is working but it seems I'm not able to open it all the way"; the log: pushes of
      // 0.1-0.2 m/s - an arm's reach of pushing moved the door only part of its swing). With the arm still and held out
      // past input.door_push_hold_m ahead of where it took the handle, the door keeps being pushed (fully 15 cm further
      // out); held back past it behind, kept being pulled. Near where it took the handle, a still arm holds the door.
      const double out = (h.position.x - g_hold.startPos.x) * g_hold.axis.x + (h.position.z - g_hold.startPos.z) * g_hold.axis.z;
      const double holdAt = cfg->GetFloat("input.door_push_hold_m", 0.15f);
      if (g_drive == 0 && std::fabs(out) > holdAt)
        g_drive = static_cast<float>(std::copysign(std::min(1.0, (std::fabs(out) - holdAt) / 0.15 + 0.3), out));
      static DWORD lastLog = 0;
      if (g_drive != 0 && GetTickCount() - lastLog > 1000)
        lastLog = GetTickCount(), LOG_I("door", "stealth by hand: arm %+.2f m/s, %+.0f cm out, door input %+.2f", g_hold.vel, out * 100, g_drive);
      break;
    }
    default:
      break;
  }
}

}  // namespace

namespace {

// Door bash (user, 2026-10-29: "Hold grip on dominant hand and while holding grip punch a door"; 2026-10-30: "I hold
// grip and punch a door and nothing happens" - it had only been noted). A hand (either, 5q), grip held, driven forward
// faster than input.strike_speed_mps with a door handle within 1 m of it: the game's own bash, chosen in its
// interaction menu like the stealth option (so only while the game offers that door). 1.5 s apart.
static DWORD g_bashCooldownUntil = 0;  // Shared by both hands.
void BashHand(uintptr_t controller, const bool grips[2], int dom) {  // One hand (5q: either hand bashes).
  static xrmath::Vec3 lastRels[2] = {};
  static double lastTs[2] = {0, 0};
  xrmath::Vec3& lastRel = lastRels[dom];
  double& lastT = lastTs[dom];
  DWORD& cooldownUntil = g_bashCooldownUntil;
  auto cfg = mod::Cfg();

  const xr::HeadPose& head = xr::Head();
  const xr::HeadPose& hp = xr::Hand(dom).grip;
  static LARGE_INTEGER freq{};
  if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
  LARGE_INTEGER q;
  QueryPerformanceCounter(&q);
  const double t = double(q.QuadPart) / freq.QuadPart;
  if (!head.valid || !hp.valid || !cfg->GetBool("input.door_bash", false)) {  // 9f: off (user: "disable that and keep the circle wheel")
    lastT = 0;
    return;
  }
  const xrmath::Vec3 rel = gestures::HeadRelative(head.orientation, head.position, hp.position);
  const double dt = t - lastT;
  const double forward = dt > 0 && dt < 0.1 && lastT > 0 ? -(rel.z - lastRel.z) / dt : 0.0;
  lastRel = rel, lastT = t;
  // PLAYTEST-5o: "holding down the grip first and punch the door": the fist must be made before the punch.
  static DWORD gripSinces[2] = {0, 0};
  DWORD& gripSince = gripSinces[dom];
  if (!grips[dom]) gripSince = 0;
  else if (!gripSince) gripSince = GetTickCount();
  if (!grips[dom] || GetTickCount() - gripSince < 150 || forward < cfg->GetFloat("input.strike_speed_mps", 1.4) || rel.z > -0.25 ||
      GetTickCount() < cooldownUntil)
    return;
  if (g_hold.phase != Phase::None && g_hold.phase != Phase::Pending) return;  // A menu replay is already running.
  xrmath::Vec3 w;
  if (!Resolve() || !camera::TrackingToWorld(hp.position, w)) return;
  // PLAYTEST-5o ("instead of punching the handle just allow the player to punch any part of the door"): the door's
  // slab runs from its hinge (the door's Location) through the handle (the knob) and a little past it; a punch within
  // 30 cm of that, at door height, hits the door.
  ScanDoors(controller);
  uintptr_t door = 0;
  double dist = 1e9;
  for (uintptr_t interaction : g_doorInteractions) {
    const uintptr_t d = DoorOf(interaction), knob = ue::Read<uintptr_t>(interaction + g_off.owner);
    if (!d || !knob) continue;
    const double hx = ue::Read<float>(d + g_off.location), hy = ue::Read<float>(d + g_off.location + 4);
    const double kx = ue::Read<float>(knob + g_off.location), ky = ue::Read<float>(knob + g_off.location + 4),
                 kz = ue::Read<float>(knob + g_off.location + 8);
    const double ex = (kx - hx) * 1.15, ey = (ky - hy) * 1.15, len2 = ex * ex + ey * ey;
    if (len2 < 1 || std::fabs(w.z - kz) > 110) continue;
    const double s = std::clamp(((w.x - hx) * ex + (w.y - hy) * ey) / len2, 0.0, 1.0);
    const double dd = std::hypot(w.x - (hx + ex * s), w.y - (hy + ey * s));
    if (dd < dist) dist = dd, door = d;
  }
  if (!door || dist > 30 || Locked(door)) return;  // Bashing doesn't open a locked door (5t).
  cooldownUntil = GetTickCount() + 1500;
  // PLAYTEST-5p ("door bash working but it seems it locks you into Sam's animation ... let this happen while letting
  // the player have freedom to move"): input.door_bash_mode "free" (default) throws the door open itself, fast (its
  // MoveTime, 1.0 s, is 0.15 s for this swing), from Sam, with no Sam animation; "game" keeps the game's own bash.
  if (cfg->GetEnum("input.door_bash_mode", "free") != "game" && g_off.moveTime >= 0) {
    if (IsOpenYaw(ue::Read<int32_t>(door + g_off.rotation + 4), ue::Read<int32_t>(door + g_off.closed + 4))) {
      LOG_I("door", "punch at %s: already open", ue::ObjName(door).c_str());
      return;
    }
    if (!g_bashRestore.door) g_bashRestore = {door, ue::Read<float>(door + g_off.moveTime), GetTickCount() + 1500};
    *reinterpret_cast<float*>(door + g_off.moveTime) = 0.15f;
    GameBash(controller, door, true);
    Swing(controller, door);
    xr::Pulse(dom, 0.9f, 0.1f);
    LOG_I("door", "punch at %s (%.0f cm from the door, %.1f m/s): bashed open", ue::ObjName(door).c_str(), dist, forward);
    return;
  }
  if (!Offered(controller, door)) {
    LOG_I("door", "punch at %s, but the game doesn't offer that door from here (no bash)", ue::ObjName(door).c_str());
    return;
  }
  g_hold = {Phase::Pending, dom, door, GetTickCount()};
  StartStealthMacro(true);
  xr::Pulse(dom, 0.9f, 0.1f);
  LOG_I("door", "punch at %s (%.0f cm from the door, %.1f m/s): bash", ue::ObjName(door).c_str(), dist, forward);
}

// Door bash with either hand (PLAYTEST-5q: "make it so both hands can do it by holding grip").
void BashCheck(uintptr_t controller, const bool grips[2]) {
  BashHand(controller, grips, input::kLeft);
  BashHand(controller, grips, input::kRight);
}

}  // namespace

void OnPlayerTick(uintptr_t controller, bool interactHeld) {
  // (g_drive is reset in OnGrips, which runs before this: resetting it here dropped the hand's push.)
  if (g_bashRestore.door && GetTickCount() >= g_bashRestore.at) {
    *reinterpret_cast<float*>(g_bashRestore.door + g_off.moveTime) = g_bashRestore.moveTime;
    GameBash(controller, g_bashRestore.door, false);
    g_bashRestore = {};
  }
  if (g_closeRetry && GetTickCount() >= g_closeRetryAt) {
    const uintptr_t d = g_closeRetry;
    g_closeRetry = 0;
    if (g_off.close && g_off.target >= 0 && IsOpenYaw(ue::Read<int32_t>(d + g_off.rotation + 4), ue::Read<int32_t>(d + g_off.closed + 4)) &&
        ue::Read<int32_t>(d + g_off.target + 4) != ue::Read<int32_t>(d + g_off.closed + 4)) {
      // 9f: the game's DoClose holds a door that would hit Sam - its Close swung it through him (stuck inside it).
      if (SamInSwing(controller, d)) {
        LOG_I("door", "%s didn't start closing: Sam is in its way, left open", ue::ObjName(d).c_str());
      } else {
        camera::CallFunction(d, g_off.close, nullptr);
        LOG_I("door", "%s didn't start closing: trying its Close", ue::ObjName(d).c_str());
      }
    }
  }
  if (Resolve()) FreeSamFromDoor(controller);  // 9f.
  // The interact button at a door: tap = Swing; hold = stealth (the same as holding grip).
  if (interactHeld && g_hold.phase == Phase::None && !g_buttonConsumed && mod::Cfg()->GetBool("input.door_hands", true) &&
      Resolve()) {
    const uintptr_t door = DoorOf(CurrentInteraction(controller));
    if (door && !Locked(door)) {  // A locked door: the button stays the game's Interaction (5t).
      g_hold = {Phase::Pending, -1, door, GetTickCount()};
      g_buttonConsumed = true;
    }
  }
  if (!interactHeld) g_buttonConsumed = false;
  if (g_hold.phase == Phase::Pending && g_hold.hand < 0) {
    if (!interactHeld) {
      Swing(controller, g_hold.door);
      g_hold = {};
    } else if (GetTickCount() - g_hold.since >= 400) {
      StartStealthMacro();
    }
  }
  if (g_hold.hand < 0 && g_hold.phase != Phase::None && g_hold.phase != Phase::Pending) TickMacro(controller, false);
}

void OnGrips(uintptr_t controller, const bool grips[2]) {
  g_drive = 0;  // This tick's hand drive, if any, is set below.
  BashCheck(controller, grips);
  if (g_hold.hand < 0) return;
  const bool held = grips[g_hold.hand];
  if (g_hold.phase == Phase::Pending) {
    const DWORD heldFor = GetTickCount() - g_hold.since;
    if (!held) {  // A click: the normal swing.
      Swing(controller, g_hold.door);
      g_hold = {};
    } else if (mod::Cfg()->GetBool("input.door_wheel", true)) {
      // 9c (user: the door circle "only appears if you hold the grip down for longer than 2 seconds ... add an option for
      // Open Door Stealth"): held 2 s at a door the game offers, the wheel - OPEN DOOR STEALTH / BASH DOOR - takes the grip
      // (the stealth chosen there is pushed open by this hand, as the long hold did); let go sooner, the normal swing.
      if (heldFor >= static_cast<DWORD>(mod::Cfg()->GetFloat("input.door_wheel_hold_ms", 1000)) && Offered(controller, g_hold.door)) {
        uintptr_t interaction = 0;
        for (uintptr_t it : g_doorInteractions)
          if (DoorOf(it) == g_hold.door) interaction = it;
        const int hand = g_hold.hand;
        const uintptr_t door = g_hold.door;
        g_hold = {};
        if (!interaction || !actionwheel::OpenStealthWheel(controller, hand, door, interaction)) {
          g_hold = {Phase::Pending, hand, door, GetTickCount()};
          StartStealthMacro();  // (No wheel: the long hold's stealth, as before.)
        }
      }
    } else if (heldFor >= 250 && Offered(controller, g_hold.door)) {  // 8p: 250 ms (was 400: "takes too long")
      StartStealthMacro();  // Stealth goes through the game's menu, so only when the game offers this door.
    }  // Held at a door the game doesn't offer from here: it swings normally on release.
    return;
  }
  TickMacro(controller, held);
}

uintptr_t NearestHandle(uintptr_t controller, const double hand[3], double reach, double& dist) {
  if (!mod::Cfg()->GetBool("input.door_hands", true) || !Resolve() || g_off.location < 0) return 0;
  ScanDoors(controller);
  uintptr_t best = 0;
  dist = reach;
  for (uintptr_t interaction : g_doorInteractions) {
    const uintptr_t knob = ue::Read<uintptr_t>(interaction + g_off.owner);  // The handle itself (moves with the door).
    if (!knob) continue;
    const double dx = ue::Read<float>(knob + g_off.location) - hand[0], dy = ue::Read<float>(knob + g_off.location + 4) - hand[1],
                 dz = ue::Read<float>(knob + g_off.location + 8) - hand[2];
    const double d = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (d < dist) dist = d, best = interaction;
  }
  return best;
}

bool ConsumingInteract() { return g_buttonConsumed || (g_hold.phase != Phase::None && g_hold.hand < 0); }

void BeginMenuOption(uintptr_t controller, int hand, uintptr_t door, bool bash, int row) {
  (void)controller;
  if (!Resolve() || !door || g_hold.phase != Phase::None) return;
  g_hold = {Phase::Pending, hand, door, GetTickCount()};
  StartStealthMacro(bash, row);  // The game's menu: the wheel's row (9d), else one notch for stealth, input.door_bash_notches for the bash.
}

bool DoorHand(int hand) { return g_hold.phase != Phase::None && g_hold.hand == hand && hand >= 0; }

bool StealthDrive(float& forward) {
  if (g_drive == 0) return false;
  forward = g_drive;
  return true;
}

bool GripDoor(uintptr_t controller, uintptr_t interaction, int hand) {
  if (!mod::Cfg()->GetBool("input.door_hands", true) || !Resolve() || g_hold.phase != Phase::None) return false;
  const uintptr_t door = DoorOf(interaction);
  if (!door) return false;
  // Any angle (PLAYTEST-5c): a handle the game doesn't offer from here still swings, unless it's locked on
  // either side (the game's own list knows which side Sam is on; we don't).
  const bool offered = Offered(controller, door);
  // PLAYTEST-5t ("some doors require being lock picked to be opened up but the grip button seemed to override that"): a
  // door locked on either side (eLocked) is the game's, offered or not: the grip presses its Interaction (locked
  // message, lockpick). Only unlocked doors are swung and dragged by the mod.
  if (Locked(door)) {
    LOG_I("door", "%s is locked: the game decides (lockpick etc.)", ue::ObjName(door).c_str());
    return false;
  }
  g_hold = {Phase::Pending, hand, door, GetTickCount()};
  LOG_I("door", "grip on %s's handle (%s)", ue::ObjName(door).c_str(), offered ? "offered by the game" : "any angle");
  return true;
}

}  // namespace scctvr::doors

namespace scctvr::doors {
// 9d (user's clip: "when opening doors it slides the player into place, fix that"): a quick grip the action wheel saw at
// an unlocked door used the game's own door opening (s_OpenDoor), which walks Sam to the handle first. The mod's swing
// instead: the door opens (or closes) by itself, Sam stays put.
bool SwingDoor(uintptr_t controller, uintptr_t door) {
  if (!controller || !door || !ue::IsLive(door) || !Resolve() || Locked(door)) return false;
  Swing(controller, door);
  return true;
}
}  // namespace scctvr::doors
